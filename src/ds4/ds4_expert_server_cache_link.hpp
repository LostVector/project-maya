// The expert cache's control connection (both ends) and the lead's cache manager. See ds4_expert_server_cache.hpp.
#pragma once

#ifdef __linux__
#include "ds4_expert_server_cache.hpp"
#include "ds4_expert_server_client.hpp"

#include <mutex>
#include <thread>

namespace maya::ds4::expert_server {

// ---- wire: a request, then a reply (TABLE: the reply's count slot rows follow it)
inline bool read_control(const Socket& socket, ControlRequest& request, Clock::time_point deadline) {
    return socket.read(&request, sizeof(request), deadline) && request.tag == control_magic;
}
inline bool write_control(const Socket& socket, const ControlReply& reply, const std::vector<SlotEntry>* table,
                          Clock::time_point deadline) {
    if (!socket.write(&reply, sizeof(reply), deadline)) return false;
    return !table || table->empty() || socket.write(table->data(), table->size() * sizeof(SlotEntry), deadline);
}
// The lead's call. TABLE fills `table`.
inline bool control_call(const Socket& socket, const ControlRequest& request, ControlReply& reply,
                         std::vector<SlotEntry>* table, Clock::time_point deadline) {
    if (!socket.write(&request, sizeof(request), deadline) || !socket.read(&reply, sizeof(reply), deadline) ||
        reply.tag != control_magic || reply.op != request.op || reply.sequence != request.sequence)
        return false;
    if (request.op != control_table) return true;
    if (!table || reply.count > (1u << slot_bits)) return false;
    table->resize(reply.count);
    return reply.count == 0 || socket.read(table->data(), table->size() * sizeof(SlotEntry), deadline);
}

// ---- the lead's manager (MAYA_DS4_EXPERT_CACHE=1 with MAYA_DS4_EXPERT_SERVER_CONTROL_PORT)
//   MAYA_DS4_EXPERT_CACHE_HALF_LIFE   CPU-lane decode picks for a pick's weight to halve (100000: about two minutes of
//                                     decode; idle time does not age the scores)
//   MAYA_DS4_EXPERT_CACHE_MARGIN      a newcomer passes the coldest held expert x this + BONUS (1.25)
//   MAYA_DS4_EXPERT_CACHE_BONUS       (4 picks)
//   MAYA_DS4_EXPERT_CACHE_INTERVAL_MS at least this long between loads (100)
class CacheManager {
public:
    static bool enabled() {
        const char* on = env("MAYA_DS4_EXPERT_CACHE");
        const char* port = env("MAYA_DS4_EXPERT_SERVER_CONTROL_PORT");
        return on && std::strcmp(on, "1") == 0 && port && *port;
    }
    static CacheManager* get() {
        static CacheManager* manager = enabled() ? new CacheManager() : nullptr;   // (lives with the process)
        return manager;
    }

    // A connection's worker reads its slots from the cache's table. The first map seen starts the manager; a worker
    // with a different map keeps its own slots.
    bool attach(Worker& worker) {
        const Manifest& map = worker.manifest();
        if (map.count == 0) return false;
        std::call_once(started_, [&] {
            digest_ = map.digest;
            std::vector<SlotEntry> slots(map.count);
            for (int key = 0; key < cache_keys; ++key)
                if (map.slots[size_t(key)] >= 0)
                    slots[size_t(map.slots[size_t(key)])] = {key / cache_experts, key % cache_experts, 0, 0};
            table_.adopt(slots);   // (a server started from the map; TABLE corrects it once connected)
            thread_ = std::jthread([this](std::stop_token stop) { run(stop); });
        });
        if (map.digest != digest_) {
            std::fprintf(stderr, "ds4: expert cache: a connection with another map keeps its fixed slots\n");
            return false;
        }
        worker.set_table(&table_, &stale_);
        return true;
    }

    // The CPU lane's decode picks (the experts the GPUs do not hold).
    void note(int layer, int expert) {
        if (layer >= 0 && layer < cache_layers && expert >= 0 && expert < cache_experts)
            counts_[size_t(SlotTable::key(layer, expert))].fetch_add(1, std::memory_order_relaxed);
    }
    const SlotTable& table() const { return table_; }

private:
    CacheManager() {
        const auto number = [](const char* name, double fallback) {
            const char* v = env(name);
            return v && *v ? std::atof(v) : fallback;
        };
        half_life_ = std::max(1.0, number("MAYA_DS4_EXPERT_CACHE_HALF_LIFE", 100000));
        policy_.margin = std::max(1.0, number("MAYA_DS4_EXPERT_CACHE_MARGIN", 1.25));
        policy_.bonus = std::max(0.0, number("MAYA_DS4_EXPERT_CACHE_BONUS", 4.0));
        interval_ = std::chrono::milliseconds(long(std::max(0.0, number("MAYA_DS4_EXPERT_CACHE_INTERVAL_MS", 100))));
        scores_.assign(cache_keys, 0.0);
        last_.assign(cache_keys, 0);
        delta_.assign(cache_keys, 0);
        minute_.assign(cache_keys, 0);
        blocked_.assign(cache_keys + (1u << slot_bits), 0);
        std::fprintf(stderr, "ds4: expert cache on: half-life %.0f picks, margin %.2f + %.1f, a load every %lld ms "
                             "at most\n", half_life_, policy_.margin, policy_.bonus, (long long) interval_.count());
    }

    bool connect() {
        sockaddr_in6 target{};
        if (!address(target, env("MAYA_DS4_EXPERT_SERVER_PEER"), env("MAYA_DS4_EXPERT_SERVER_CONTROL_PORT"))) {
            std::fprintf(stderr, "ds4: expert cache: invalid MAYA_DS4_EXPERT_SERVER_PEER / _CONTROL_PORT\n");
            return false;
        }
        const char* link = env("MAYA_DS4_EXPERT_SERVER_INTERFACE");
        socket_ = Worker::connect_stream(target, link ? link : default_interface, digest_, control_mode);
        return socket_.get() >= 0 && sync();
    }

    bool sync() {
        ControlRequest request;
        request.op = control_table;
        request.sequence = ++sequence_;
        ControlReply reply;
        std::vector<SlotEntry> slots;
        if (!control_call(socket_, request, reply, &slots, Clock::now() + std::chrono::seconds(5)) ||
            reply.status != control_ok || slots.size() != table_.slots().size()) {
            socket_.reset();
            return false;
        }
        table_.adopt(slots);
        for (const auto& s : slots)   // (held experts start at the bar a newcomer must pass, not at nothing)
            if (s.layer >= 0) {
                double& score = scores_[size_t(SlotTable::key(s.layer, s.expert))];
                score = std::max(score, policy_.bonus);
            }
        size_t held = 0;
        for (const auto& s : slots) held += s.layer >= 0;
        std::fprintf(stderr, "ds4: expert cache: synced with the expert server, %zu of %zu slots held\n", held,
                     slots.size());
        return true;
    }

    void decay_and_count() {
        std::vector<uint32_t>& delta = delta_;
        uint64_t picks = 0;
        for (int key = 0; key < cache_keys; ++key) {
            const uint32_t count = counts_[size_t(key)].load(std::memory_order_relaxed);
            delta[size_t(key)] = count - last_[size_t(key)];
            last_[size_t(key)] = count;
            picks += delta[size_t(key)];
        }
        if (picks == 0) return;
        const double factor = std::exp2(-double(picks) / half_life_);
        for (int key = 0; key < cache_keys; ++key)
            scores_[size_t(key)] = scores_[size_t(key)] * factor + double(delta[size_t(key)]);
    }

    bool load(const CachePolicy::Move& move) {
        const uint32_t slot = uint32_t(move.slot);
        const auto& current = table_.slots()[slot];
        const uint32_t generation = next_generation(current.generation);
        table_.retire(slot);   // (no new pick names the slot from here on)
        ControlRequest request;
        request.op = control_load;
        request.sequence = ++sequence_;
        request.slot = slot;
        request.generation = generation;
        request.layer = move.key / cache_experts;
        request.expert = move.key % cache_experts;
        ControlReply reply;
        const bool answered = control_call(socket_, request, reply, nullptr, Clock::now() + std::chrono::seconds(10));
        if (answered && reply.status == control_ok) {
            table_.assign(slot, request.layer, request.expert, generation);
            ++loads_;
            load_us_ += reply.micros;
            return true;
        }
        ++failed_;
        table_.empty_slot(slot, generation);
        if (!answered) {   // (the server's state is unknown until TABLE: reconnect)
            socket_.reset();
            return false;
        }
        std::fprintf(stderr, "ds4: expert cache: load of layer %d expert %d failed: %s\n", request.layer,
                     request.expert, control_status_text(reply.status));
        blocked_[size_t(move.key)] = 1;   // (this expert is not tried again until a reconnect)
        return true;
    }

    void report() {
        uint64_t total = 0, held = 0;
        for (int key = 0; key < cache_keys; ++key) {
            const uint32_t count = counts_[size_t(key)].load(std::memory_order_relaxed);
            const uint32_t delta = count - minute_[size_t(key)];
            minute_[size_t(key)] = count;
            total += delta;
            if (table_.get(key / cache_experts, key % cache_experts) >= 0) held += delta;
        }
        const uint64_t loads = loads_ - reported_loads_;
        if (total == 0 && loads == 0) return;
        std::fprintf(stderr, "ds4: expert cache: %.1f%% of %llu CPU-lane decode picks held by the expert server; "
                             "%llu loads (%.1f ms each), %llu failed, %llu stale replies in all\n",
                     total ? 100.0 * double(held) / double(total) : 0.0, (unsigned long long) total,
                     (unsigned long long) loads, loads ? double(load_us_ - reported_us_) / 1e3 / double(loads) : 0.0,
                     (unsigned long long) failed_, (unsigned long long) stale_.load(std::memory_order_relaxed));
        reported_loads_ = loads_;
        reported_us_ = load_us_;
    }

    void run(std::stop_token stop) {
        auto retry = Clock::now();
        auto backoff = std::chrono::milliseconds(1000);
        auto last_load = Clock::now() - interval_;
        auto last_report = Clock::now();
        uint64_t seen_stale = 0;
        while (!stop.stop_requested()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            decay_and_count();
            const auto now = Clock::now();
            if (now - last_report >= std::chrono::seconds(60)) {
                report();
                last_report = now;
            }
            if (socket_.get() < 0) {
                if (now < retry) continue;
                if (!connect()) {
                    retry = now + backoff;
                    backoff = std::min(2 * backoff, std::chrono::milliseconds(30000));
                    continue;
                }
                backoff = std::chrono::milliseconds(1000);
                std::fill(blocked_.begin(), blocked_.end(), 0);
                seen_stale = stale_.load(std::memory_order_relaxed);
            }
            if (const uint64_t s = stale_.load(std::memory_order_relaxed); s != seen_stale) {
                seen_stale = s;   // (a stale reply: the server's table differs from ours)
                if (!sync()) continue;
            }
            if (now - last_load < interval_) continue;
            const auto move = policy_.choose(scores_, table_.slots(), &blocked_);
            if (move.key < 0) continue;
            last_load = now;
            load(move);
        }
    }

    SlotTable table_;
    std::once_flag started_;
    std::string digest_;
    std::array<std::atomic<uint32_t>, cache_keys> counts_{};
    std::atomic<uint64_t> stale_{0};
    // (the manager's thread)
    Socket socket_;
    CachePolicy policy_;
    double half_life_ = 2048;
    std::chrono::milliseconds interval_{100};
    std::vector<double> scores_;
    std::vector<uint32_t> last_, minute_, delta_;
    std::vector<uint8_t> blocked_;
    uint64_t loads_ = 0, failed_ = 0, load_us_ = 0, reported_loads_ = 0, reported_us_ = 0;
    uint32_t sequence_ = 0;
    std::jthread thread_;
};

}  // namespace maya::ds4::expert_server
#endif
