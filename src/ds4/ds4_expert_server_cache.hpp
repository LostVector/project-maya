// The expert server's slots as a cache (MAYA_DS4_EXPERT_CACHE=1): which routed experts the server holds follows the
// lead's recent decode routing instead of a fixed map.
//
// The server keeps a fixed pool of slots (the map's count) and a store with every expert (tools/ds4/
// export_expert_store.py). The lead owns the policy: it scores each expert by its recent picks on the CPU lane, and when
// one outside the server is hotter than the coldest one inside by a margin, it asks the server over a control
// connection to load it into that slot. A pick names its slot together with the slot's generation (encode()); the
// server answers a request naming an old generation with a stale reply, and the lead computes those picks itself. So a
// slot that changes under a request in flight can cost time, never a wrong result.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

namespace maya::ds4::expert_server {

inline constexpr int cache_layers = 40, cache_experts = 384;
inline constexpr int cache_keys = cache_layers * cache_experts;

// A pick's slot field: the slot in the low 16 bits, the slot's generation in the next 15 (the value stays positive, so
// "< 0" still means the server does not hold the expert). Generation 0 is a map's own slot, so a lead or server
// without the cache sends and expects the plain slot.
inline constexpr uint32_t slot_bits = 16, slot_mask = (1u << slot_bits) - 1, generation_mask = 0x7fff;
inline constexpr int32_t encode_slot(uint32_t slot, uint32_t generation) {
    return int32_t((slot & slot_mask) | ((generation & generation_mask) << slot_bits));
}
inline constexpr uint32_t slot_of(uint32_t value) { return value & slot_mask; }
inline constexpr uint32_t generation_of(uint32_t value) { return (value >> slot_bits) & generation_mask; }
inline constexpr uint32_t next_generation(uint32_t generation) { return (generation + 1) & generation_mask; }

// ---- the control connection: one request, one reply, in order
inline constexpr uint32_t control_magic = 0x43505255;
inline constexpr char control_mode = 'C';
enum ControlOp : uint32_t { control_load = 1, control_table = 2 };
enum ControlStatus : uint32_t {
    control_ok = 0, control_bad_request = 1, control_no_store = 2, control_read_failed = 3, control_digest_mismatch = 4,
    control_copy_failed = 5,
};
struct ControlRequest {
    uint32_t tag = control_magic, op = 0, sequence = 0, slot = 0, generation = 0;
    int32_t layer = -1, expert = -1;
    uint32_t reserved = 0;
};
struct ControlReply {
    uint32_t tag = control_magic, op = 0, sequence = 0, status = 0, slot = 0, generation = 0, count = 0, micros = 0;
};
// A slot's contents (TABLE's rows, the server's saved state): layer -1 while empty or loading.
struct SlotEntry {
    int32_t layer = -1, expert = -1;
    uint32_t generation = 0, reserved = 0;
    bool operator==(const SlotEntry&) const = default;
};
static_assert(sizeof(ControlRequest) == 32 && sizeof(ControlReply) == 32 && sizeof(SlotEntry) == 16);

inline const char* control_status_text(uint32_t status) {
    switch (status) {
        case control_ok: return "ok";
        case control_bad_request: return "bad request";
        case control_no_store: return "no expert store";
        case control_read_failed: return "store read failed";
        case control_digest_mismatch: return "store digest mismatch";
        case control_copy_failed: return "device copy failed";
        default: return "unknown status";
    }
}

// ---- the server's saved slot table: "<map digest>", then "<slot> <layer> <expert> <generation>" per held slot
inline bool read_slot_state(const std::string& path, const std::string& digest, std::vector<SlotEntry>& slots) {
    std::ifstream in(path);
    std::string first;
    if (!(in >> first) || first != digest) return false;
    std::vector<SlotEntry> out(slots.size());
    std::string line;
    std::getline(in, line);
    while (std::getline(in, line)) {
        std::istringstream row(line);
        long slot;
        SlotEntry entry;
        if (!(row >> slot >> entry.layer >> entry.expert >> entry.generation) || slot < 0 || size_t(slot) >= out.size() ||
            entry.layer < 0 || entry.layer >= cache_layers || entry.expert < 0 || entry.expert >= cache_experts ||
            entry.generation > generation_mask)
            return false;
        out[size_t(slot)] = entry;
    }
    if (in.bad()) return false;
    // (an expert in two slots: not a state this code writes)
    std::vector<uint8_t> seen(cache_keys, 0);
    for (const auto& entry : out)
        if (entry.layer >= 0 && seen[size_t(entry.layer * cache_experts + entry.expert)]++) return false;
    slots = std::move(out);
    return true;
}

inline bool write_slot_state(const std::string& path, const std::string& digest, const std::vector<SlotEntry>& slots) {
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        out << digest << "\n";
        for (size_t slot = 0; slot < slots.size(); ++slot)
            if (slots[slot].layer >= 0)
                out << slot << ' ' << slots[slot].layer << ' ' << slots[slot].expert << ' ' << slots[slot].generation
                    << '\n';
        out.flush();
        if (!out) return false;
    }
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}

// ---- the lead's view: (layer, expert) -> the encoded slot or -1, read by the decode and prefill threads
class SlotTable {
public:
    SlotTable() { clear(); }
    void clear() {
        for (auto& entry : entries_) entry.store(-1, std::memory_order_relaxed);
        slots_.clear();
        synced_.store(false, std::memory_order_release);
    }
    // a server's whole table (TABLE, or a map's slots at generation 0)
    void adopt(const std::vector<SlotEntry>& slots) {
        for (auto& entry : entries_) entry.store(-1, std::memory_order_relaxed);
        slots_ = slots;
        for (size_t slot = 0; slot < slots_.size(); ++slot)
            if (slots_[slot].layer >= 0)
                entries_[key(slots_[slot].layer, slots_[slot].expert)].store(
                    encode_slot(uint32_t(slot), slots_[slot].generation), std::memory_order_relaxed);
        synced_.store(true, std::memory_order_release);
    }
    int32_t get(int layer, int expert) const {
        if (layer < 0 || layer >= cache_layers || expert < 0 || expert >= cache_experts ||
            !synced_.load(std::memory_order_acquire))
            return -1;
        return entries_[key(layer, expert)].load(std::memory_order_acquire);
    }
    // a slot leaves the lead's routing before the server overwrites it
    void retire(uint32_t slot) {
        auto& s = slots_.at(slot);
        if (s.layer >= 0) entries_[key(s.layer, s.expert)].store(-1, std::memory_order_release);
        s.layer = s.expert = -1;
    }
    // a load that failed: the server left the slot empty at this generation
    void empty_slot(uint32_t slot, uint32_t generation) {
        retire(slot);
        slots_.at(slot).generation = generation;
    }
    void assign(uint32_t slot, int layer, int expert, uint32_t generation) {
        auto& s = slots_.at(slot);
        s = {layer, expert, generation, 0};
        entries_[key(layer, expert)].store(encode_slot(slot, generation), std::memory_order_release);
    }
    const std::vector<SlotEntry>& slots() const { return slots_; }   // (the manager's thread)
    bool synced() const { return synced_.load(std::memory_order_acquire); }
    static int key(int layer, int expert) { return layer * cache_experts + expert; }

private:
    std::array<std::atomic<int32_t>, cache_keys> entries_;
    std::vector<SlotEntry> slots_;
    std::atomic<bool> synced_{false};
};

// ---- the policy: scores are decayed pick counts; one move at a time
struct CachePolicy {
    double margin = 1.25;   // a newcomer's score must pass the coldest held one's x margin + bonus
    double bonus = 4.0;
    struct Move {
        int key = -1;          // the expert to load
        int slot = -1;         // the slot it replaces
    };
    // scores[key]; slots: the held table (layer -1: empty slot, taken first). pending: keys not to choose now.
    Move choose(const std::vector<double>& scores, const std::vector<SlotEntry>& slots,
                const std::vector<uint8_t>* blocked = nullptr) const {
        Move move;
        double cold = std::numeric_limits<double>::infinity();
        std::vector<uint8_t> held(cache_keys, 0);
        for (size_t slot = 0; slot < slots.size(); ++slot) {
            const auto& s = slots[slot];
            const double score = s.layer < 0 ? -1.0 : scores[size_t(SlotTable::key(s.layer, s.expert))];
            if (s.layer >= 0) held[size_t(SlotTable::key(s.layer, s.expert))] = 1;
            if (blocked && (*blocked)[cache_keys + slot]) continue;   // (a slot whose load just failed)
            if (score < cold) cold = score, move.slot = int(slot);
        }
        if (move.slot < 0) return {};
        double hot = -1.0;
        for (int key = 0; key < cache_keys; ++key)
            if (!held[size_t(key)] && !(blocked && (*blocked)[size_t(key)]) && scores[size_t(key)] > hot)
                hot = scores[size_t(key)], move.key = key;
        if (move.key < 0 || !(hot > (cold < 0 ? 0.0 : cold) * margin + bonus)) return {};
        return move;
    }
};

}  // namespace maya::ds4::expert_server
