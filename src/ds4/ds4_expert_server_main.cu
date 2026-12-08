#include "ds4_expert_server_cache_link.hpp"
#include "ds4_expert_server_client.hpp"
#include "ds4_expert_server_sessions.hpp"
#include "ds4_expert_server_weights.hpp"

#include "ds4_gguf.cuh"
#include "ds4_kernels.cuh"

#include "ds4_expert_server_exl3.hpp"
#include "maya/kernels/cpu/exl3_ref.hpp"

#include <cctype>
#include <fstream>
#include <memory>
#include <span>
#include <stdexcept>
#include <thread>

namespace {
namespace gg = maya::ds4::gguf;
namespace wire = maya::ds4::expert_server;
namespace x3 = maya::kernels::exl3;
namespace cpu = maya::kernels::cpu;

// Under "auto" a Strix Halo iGPU drops to its idle clock between decode
// frames, and a frame after a few milliseconds of idle took about 2.3x as
// long. Report the device's amdgpu power level at startup.
void report_power_level() {
    int device = 0;
    char bus[32]{};
    if (hipGetDevice(&device) != hipSuccess || hipDeviceGetPCIBusId(bus, sizeof bus, device) != hipSuccess) {
        (void) hipGetLastError();
        return;
    }
    for (char& c : bus) c = char(std::tolower(static_cast<unsigned char>(c)));
    std::ifstream file(std::string("/sys/bus/pci/devices/") + bus + "/power_dpm_force_performance_level");
    std::string level;
    if (!(file >> level)) return;
    if (level == "high")
        std::fprintf(stderr, "GPU power level: high\n");
    else
        std::fprintf(stderr, "warning: GPU %s power level is %s; decode frames after idle run slower. "
                     "Set it to high (docs/DS4-EXPERT-SERVER.md#gpu-clocks)\n", bus, level.c_str());
}
using namespace std::chrono_literals;

void check(cudaError_t result) {
    if (result != cudaSuccess) throw std::runtime_error(cudaGetErrorString(result));
}

struct Stream {
    cudaStream_t handle{};
    Stream() { check(cudaStreamCreate(&handle)); }
    explicit Stream(unsigned flags) { check(cudaStreamCreateWithFlags(&handle, flags)); }
    ~Stream() { cudaStreamDestroy(handle); }
};

template <typename T>
struct Device {
    T* data{};
    explicit Device(size_t count) {
        check(cudaMalloc(reinterpret_cast<void**>(&data), count * sizeof(T)));
    }
    ~Device() { cudaFree(data); }
    Device(const Device&) = delete;

    void upload(const T* source, size_t count, cudaStream_t stream) const {
        check(cudaMemcpyAsync(data, source, count * sizeof(T), cudaMemcpyHostToDevice, stream));
    }
};

// Page-locked request and reply buffers for decode sessions. The decode
// listener serves one session at a time, so a single pair is enough.
class PinnedIo {
    static constexpr size_t floats = size_t(wire::max_rows) * wire::dimension;
    float* data_{};

public:
    PinnedIo() {
        check(hipHostMalloc(reinterpret_cast<void**>(&data_), 2 * floats * sizeof(float), hipHostMallocNonCoherent));
    }
    ~PinnedIo() { (void)hipHostFree(data_); }
    PinnedIo(const PinnedIo&) = delete;
    PinnedIo& operator=(const PinnedIo&) = delete;

    std::span<float> input(size_t size) const { return {data_, size}; }
    std::span<float> output(size_t size) const { return {data_ + floats, size}; }
};

class Experts {
    static constexpr int stride = 8;
    static constexpr int entries = wire::max_rows * stride;
    static constexpr int activations = wire::max_rows * wire::dimension;
    static constexpr size_t experts_per_slab = 32;

    Stream stream_;
    std::vector<std::unique_ptr<Device<uint8_t>>> slabs_;
    std::vector<uint8_t*> resident_;
    std::vector<x3::ExpertLayout> exl3_layouts_;
    Device<unsigned long long> plan_{entries}, groups_{entries};
    Device<int> starts_{entries + 1}, indices_{entries}, count_{1}, input_rows_{entries}, output_rows_{entries};
    Device<uint16_t> prefill_hidden_{entries * wire::feed_forward};
    Device<float> scales_{entries}, input_{activations}, hidden_{entries * wire::feed_forward},
        partial_{entries * wire::dimension}, output_{activations};
    // The expert cache (ds4_expert_server_cache.hpp): each slot's expert and generation. A request's picks are checked
    // and its compute runs under table_mutex_; a load changes a slot's entry under it and copies outside it.
    std::mutex table_mutex_;
    std::vector<wire::SlotEntry> slots_;
    std::vector<uint8_t> loading_;
    Stream copy_stream_{cudaStreamNonBlocking};   // (a load never waits for, or holds up, the compute stream)

public:
    void init_table(const wire::Manifest& map) {
        slots_.assign(map.count, {});
        loading_.assign(map.count, 0);
        for (int key = 0; key < wire::cache_keys; ++key)
            if (map.slots[size_t(key)] >= 0)
                slots_[size_t(map.slots[size_t(key)])] = {key / wire::cache_experts, key % wire::cache_experts, 0, 0};
    }
    std::mutex& table_mutex() { return table_mutex_; }
    void empty_slot(uint32_t slot, uint32_t generation) {
        const std::lock_guard lock(table_mutex_);
        slots_.at(slot) = {-1, -1, generation & wire::generation_mask, 0};
    }
    // (under table_mutex) every pick's slot held at its generation; the picks then name the plain slot
    bool admit(std::vector<wire::Pick>& picks) const {
        for (auto& pick : picks) {
            const uint32_t slot = wire::slot_of(pick.slot);
            if (slot >= slots_.size() || loading_[slot] || slots_[slot].layer < 0 ||
                slots_[slot].generation != wire::generation_of(pick.slot))
                return false;
            pick.slot = slot;
        }
        return true;
    }
    std::vector<wire::SlotEntry> table() {
        const std::lock_guard lock(table_mutex_);
        return slots_;
    }
    // One expert from the store into a slot at a new generation; a wire::ControlStatus. `staging` holds an expert.
    uint32_t load_slot(uint32_t slot, int layer, int expert, uint32_t generation, const wire::ExpertStore& store,
                       uint8_t* staging) {
        if (!exl3_layouts_.empty()) return wire::control_bad_request;   // (MXFP4 slots only)
        if (slot >= slots_.size() || generation > wire::generation_mask) return wire::control_bad_request;
        {
            const std::lock_guard lock(table_mutex_);
            for (size_t other = 0; other < slots_.size(); ++other)
                if (other != slot && slots_[other].layer == layer && slots_[other].expert == expert)
                    return wire::control_bad_request;   // (an expert held twice)
        }
        if (const uint32_t status = store.read(layer, expert, staging); status != wire::control_ok) return status;
        {
            const std::lock_guard lock(table_mutex_);   // (after any compute that may use the slot's old expert)
            slots_[slot] = {-1, -1, generation, 0};
            loading_[slot] = 1;
        }
        const bool copied =
            cudaMemcpyAsync(resident_[slot], staging, wire::expert_bytes, cudaMemcpyHostToDevice, copy_stream_.handle) ==
                cudaSuccess &&
            cudaStreamSynchronize(copy_stream_.handle) == cudaSuccess;
        // MAYA_DS4_EXPERT_CACHE_VERIFY=1: the slot read back and compared with the store's checked bytes
        static const bool verify = [] {
            const char* v = std::getenv("MAYA_DS4_EXPERT_CACHE_VERIFY");
            return v && std::strcmp(v, "1") == 0;
        }();
        bool same = copied;
        if (copied && verify) {
            std::vector<uint8_t> back(wire::expert_bytes);
            same = cudaMemcpyAsync(back.data(), resident_[slot], back.size(), cudaMemcpyDeviceToHost,
                                   copy_stream_.handle) == cudaSuccess &&
                   cudaStreamSynchronize(copy_stream_.handle) == cudaSuccess &&
                   std::memcmp(back.data(), staging, back.size()) == 0;
            if (!same) std::fprintf(stderr, "maya-expert-server: slot %u readback differs from the store\n", slot);
        }
        const std::lock_guard lock(table_mutex_);
        loading_[slot] = 0;
        if (!same) {
            (void) cudaGetLastError();
            return wire::control_copy_failed;
        }
        slots_[slot] = {layer, expert, generation, 0};
        return wire::control_ok;
    }

    void load(const std::vector<wire::WeightSegment>& segments, const wire::Manifest& map) {
        wire::load_weight_segments(segments, map, [&](size_t slot, const std::vector<uint8_t>& expert) {
            if (slot % experts_per_slab == 0) {
                const size_t count = std::min(experts_per_slab, map.count - slot);
                slabs_.push_back(std::make_unique<Device<uint8_t>>(count * wire::expert_bytes));
            }
            auto* destination = slabs_.back()->data + slot % experts_per_slab * wire::expert_bytes;
            resident_.push_back(destination);
            check(cudaMemcpyAsync(destination, expert.data(), expert.size(), cudaMemcpyHostToDevice, stream_.handle));
            check(cudaStreamSynchronize(stream_.handle));
        });
        std::fprintf(stderr, "Loaded %zu experts (%zu bytes)\n", resident_.size(), map.count * wire::expert_bytes);
    }

    void load_exl3(wire::NativeExl3& native, const wire::Manifest& map) {
        const auto& layouts = native.layouts();
        size_t end = 0, first = 0, bytes = 0;
        const auto digest = native.visit([&](size_t slot, const auto& layout, const auto& blob) {
            if (slot == end) {
                first = slot;
                do { ++end; }
                while (end < layouts.size() && end - first < experts_per_slab && layouts[end].k2 == layout.k2);
                slabs_.push_back(std::make_unique<Device<uint8_t>>((end - first) * layout.bytes));
            }
            auto* destination = slabs_.back()->data + (slot - first) * layout.bytes;
            resident_.push_back(destination);
            x3::ExpertLayout device;
            for (int role = 0; role < 3; ++role) {
                device.k2[role] = layout.k2[role];
                device.trellis[role] = layout.offsets[role][0];
                device.suh[role] = layout.offsets[role][1];
                device.svh[role] = layout.offsets[role][2];
            }
            exl3_layouts_.push_back(device);
            check(cudaMemcpyAsync(destination, blob.data(), blob.size(), cudaMemcpyHostToDevice, stream_.handle));
            check(cudaStreamSynchronize(stream_.handle));
            bytes += blob.size();
        });
        if (digest != map.digest) throw std::runtime_error("native EXL3 tensors do not match the placement digest");
        std::fprintf(stderr, "Loaded %zu EXL3 experts directly from native shards (%zu bytes)\n", resident_.size(), bytes);
    }

    char mode(bool prefill) const {
        if (exl3_layouts_.empty()) return prefill ? 'P' : 'K';
        return prefill ? wire::exl3_prefill_mode : wire::exl3_decode_mode;
    }

    bool compute(uint32_t rows, std::vector<wire::Pick>& picks,
                 std::span<const float> input, std::span<float> output, bool prefill) {
        if (picks.empty()) return false;
        std::array<unsigned long long, entries> plan{}, groups{};
        std::array<float, entries> scales{};
        std::array<int, entries + 1> starts{};
        std::array<int, entries> indices{};
        std::sort(picks.begin(), picks.end(), [](const auto& a, const auto& b) { return a.slot < b.slot; });
        uint32_t previous = UINT32_MAX;
        int group_count = 0, index_count = 0;
        for (const auto& pick : picks) {
            if (pick.slot >= resident_.size() || pick.row >= rows || pick.original_pick >= wire::picks_per_row ||
                !std::isfinite(pick.weight)) return false;
            if (!exl3_layouts_.empty() &&
                !std::equal(std::begin(exl3_layouts_[pick.slot].k2), std::end(exl3_layouts_[pick.slot].k2),
                            std::begin(exl3_layouts_[picks.front().slot].k2))) return false;
            const auto address = reinterpret_cast<unsigned long long>(resident_[pick.slot]);
            const auto position = pick.row * stride + pick.original_pick;
            if (plan[position]) return false;
            plan[position] = address;
            scales[position] = pick.weight;
            if (pick.slot != previous) {
                starts[group_count] = index_count;
                groups[group_count++] = address;
                previous = pick.slot;
            }
            indices[index_count++] = int(position);
        }
        starts[group_count] = index_count;
        const auto stream = stream_.handle;
        plan_.upload(plan.data(), rows * stride, stream);
        scales_.upload(scales.data(), rows * stride, stream);
        groups_.upload(groups.data(), group_count, stream);
        starts_.upload(starts.data(), group_count + 1, stream);
        indices_.upload(indices.data(), index_count, stream);
        count_.upload(&group_count, 1, stream);
        input_.upload(input.data(), input.size(), stream);

        maya::kernels::exl3::WinArgs args{};
        args.grp_ptr = groups_.data;
        args.grp_start = starts_.data;
        args.grp_ent = indices_.data;
        args.n_groups = count_.data;
        args.plan_ptr = plan_.data;
        args.plan_w = scales_.data;
        args.x = input_.data;
        args.x_stride = wire::dimension;
        args.h = hidden_.data;
        args.part = partial_.data;
        args.out = output_.data;
        args.out_stride = wire::dimension;
        if (exl3_layouts_.empty()) {
            args.lay.fmt = gg::kFmtMXFP4;
            for (int role = 0; role < 3; ++role) args.lay.trellis[role] = role * wire::matrix_bytes;
        } else {
            args.lay = exl3_layouts_[picks.front().slot];
        }
        args.k = wire::picks_per_row;
        args.n_embd = wire::dimension;
        args.n_ff = wire::feed_forward;
        args.limit = wire::swiglu_limit;
        args.T = int(rows);
        if (prefill) {
            std::array<int, entries> rows_by_pick{}, position{};
            position.fill(-1);
            for (int i = 0; i < index_count; ++i) {
                rows_by_pick[i] = indices[i] / stride;
                position[indices[i]] = i;
            }
            input_rows_.upload(rows_by_pick.data(), index_count, stream);
            output_rows_.upload(position.data(), rows * stride, stream);
            maya::kernels::exl3::SetArgs set{};
            set.eptr = groups_.data;
            set.lay = args.lay;
            set.n_exp = group_count;
            set.n_embd = wire::dimension;
            set.n_ff = wire::feed_forward;
            set.limit = wire::swiglu_limit;
            set.bounds = starts_.data;
            for (int i = 0; i < group_count; ++i)
                set.max_rows = std::max(set.max_rows, starts[i+1] - starts[i]);
            if (exl3_layouts_.empty()) {
                gg::resident_prefill(set, input_.data, input_rows_.data, prefill_hidden_.data, partial_.data, stream);
            } else {
                if (!x3::mixed_supported(set.lay)) return false;
                // All pointers in this frame use the same EXL3 layout. The
                // pointer-based set kernels can address experts across slabs.
                const auto [lo, hi] = std::minmax_element(groups.begin(), groups.begin() + group_count);
                set.mix.n = 1;
                set.mix.lo[0] = *lo;
                set.mix.hi[0] = *hi + 1;
                set.mix.lay[0] = set.lay;
                x3::set_gate_up(set, input_.data, wire::dimension, input_rows_.data, prefill_hidden_.data,
                               wire::feed_forward, stream);
                x3::set_down(set, prefill_hidden_.data, wire::feed_forward, partial_.data, wire::dimension, stream);
            }
            check(cudaMemsetAsync(output_.data, 0, output.size() * sizeof(float), stream));
            maya::ds4::moe_combine(output_.data, partial_.data, output_rows_.data, scales_.data,
                                  rows, wire::picks_per_row, 0, index_count, wire::dimension, stream);
        } else {
            const bool ok = exl3_layouts_.empty() ? gg::win_experts(args, stream, /*cpu_order=*/true)
                                                  : x3::win_experts(args, stream);
            if (!ok) throw std::runtime_error("remote decode kernel rejected the expert job");
        }
        check(cudaMemcpyAsync(output.data(), output_.data, output.size() * sizeof(float),
                              cudaMemcpyDeviceToHost, stream));
        check(cudaStreamSynchronize(stream));
        return exl3_layouts_.empty() ? gg::launch_errors() == 0 : x3::launch_errors() == 0;
    }
};

void serve_peer(const wire::Socket& socket, Experts& experts, const wire::Manifest& map,
                bool prefill, std::mutex* shared_compute = nullptr, const PinnedIo* pinned = nullptr) {
    if (!wire::accept_placement(socket, map.digest, experts.mode(prefill))) return;

    std::vector<wire::Pick> picks;
    std::vector<float> input_storage, output_storage;
    // Keep an idle session until TCP closes it or a newer session supersedes it.
    while (socket.ready(POLLIN, wire::Clock::time_point::max())) {
        wire::Request request{};
        const auto deadline = wire::Clock::now() + 2s;
        if (!socket.read(&request, sizeof(request), deadline) || request.tag != wire::magic ||
            request.rows == 0 || request.rows > wire::max_rows || request.picks == 0 ||
            request.picks > request.rows * wire::picks_per_row) return;
        picks.resize(request.picks);
        const size_t size = size_t(request.rows) * wire::dimension;
        std::span<float> input, output;
        if (pinned) {
            input = pinned->input(size);
            output = pinned->output(size);
        } else {
            input_storage.resize(size);
            output_storage.resize(size);
            input = input_storage;
            output = output_storage;
        }
        if (!socket.read(picks.data(), picks.size() * sizeof(wire::Pick), deadline) ||
            !socket.read(input.data(), input.size() * sizeof(float), deadline)) return;
        const auto start = wire::Clock::now();
        // Prefill sessions use session-local host buffers. The pinned pair belongs to
        // the decode listener's single session. Both listeners serialize use of the
        // shared device buffers, kernels and weights.
        std::unique_lock<std::mutex> compute_lock;
        if (shared_compute) compute_lock = std::unique_lock(*shared_compute);
        std::unique_lock table_lock(experts.table_mutex());
        if (!experts.admit(picks)) {
            // A slot generation the server no longer holds (the expert cache moved it): a stale reply, no rows. The
            // lead computes the picks itself.
            table_lock.unlock();
            if (compute_lock.owns_lock()) compute_lock.unlock();
            const wire::Reply stale{request.sequence, 0, 0};
            if (!socket.write(&stale, sizeof(stale), deadline)) return;
            continue;
        }
        if (!experts.compute(request.rows, picks, input, output, prefill)) return;
        table_lock.unlock();
        if (compute_lock.owns_lock()) compute_lock.unlock();
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(wire::Clock::now() - start).count();
        const wire::Reply reply{request.sequence, request.rows, uint64_t(elapsed)};
        if (!socket.write(&reply, sizeof(reply), deadline) ||
            !socket.write(output.data(), output.size() * sizeof(float), deadline)) return;
    }
}

// The expert cache's options (--store, --cache-state, --control-port).
struct CacheOptions {
    const char* store = nullptr;        // the store; its index is <store>.index
    const char* state = nullptr;        // the slot table, saved after each load and restored at start
    const char* control_port = nullptr;
};

// The lead's control connection: TABLE (the slots' experts and generations) and LOAD (a store expert into a slot).
void serve_control(const wire::Socket& socket, Experts& experts, const wire::Manifest& map,
                   const wire::ExpertStore& store, const char* state, uint8_t* staging) {
    if (!wire::accept_placement(socket, map.digest, wire::control_mode)) return;
    while (socket.ready(POLLIN, wire::Clock::time_point::max())) {
        wire::ControlRequest request;
        if (!wire::read_control(socket, request, wire::Clock::now() + 2s)) return;
        wire::ControlReply reply;
        reply.op = request.op;
        reply.sequence = request.sequence;
        if (request.op == wire::control_table) {
            const auto table = experts.table();
            reply.count = uint32_t(table.size());
            if (!wire::write_control(socket, reply, &table, wire::Clock::now() + 2s)) return;
            continue;
        }
        if (request.op == wire::control_load) {
            const auto start = wire::Clock::now();
            reply.slot = request.slot;
            reply.generation = request.generation;
            reply.status = experts.load_slot(request.slot, request.layer, request.expert, request.generation, store,
                                             staging);
            reply.micros = uint32_t(std::chrono::duration_cast<std::chrono::microseconds>(
                wire::Clock::now() - start).count());
            if (reply.status == wire::control_ok && state && !wire::write_slot_state(state, map.digest, experts.table()))
                std::fprintf(stderr, "maya-expert-server: cannot save the slot table to %s\n", state);
        } else {
            reply.status = wire::control_bad_request;
        }
        if (!wire::write_control(socket, reply, nullptr, wire::Clock::now() + 2s)) return;
    }
}

bool admitted(int fd, const sockaddr_in6& peer, const in6_addr& required_local, const wire::PeerPolicy& policy) {
    if (peer.sin6_family != AF_INET6 || !IN6_IS_ADDR_LINKLOCAL(&peer.sin6_addr)) return false;
    sockaddr_in6 local{};
    socklen_t length = sizeof(local);
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&local), &length) != 0 ||
        length != sizeof(local) || local.sin6_family != AF_INET6 ||
        std::memcmp(&local.sin6_addr, &required_local, sizeof(required_local)) != 0) return false;
    const unsigned index = local.sin6_scope_id ? local.sin6_scope_id : peer.sin6_scope_id;
    char name[IF_NAMESIZE];
    return index && if_indextoname(index, name) && policy.admits(peer.sin6_addr, name);
}

void accept_peers(std::stop_token stop, const wire::Socket& listener, const in6_addr& allowed_local,
                  const wire::PeerPolicy& policy, wire::Sessions& sessions) {
    try {
        while (!stop.stop_requested()) {
            pollfd endpoint{listener.get(), POLLIN, 0};
            const int ready = poll(&endpoint, 1, 250);
            if (ready < 0 && errno == EINTR) continue;
            if (ready < 0) throw std::runtime_error(std::strerror(errno));
            if (!ready) continue;
            if (!(endpoint.revents & POLLIN)) throw std::runtime_error("TCP listener poll failure");
            sockaddr_in6 remote{};
            socklen_t length = sizeof(remote);
            wire::Socket peer(accept4(listener.get(), reinterpret_cast<sockaddr*>(&remote), &length,
                                      SOCK_CLOEXEC | SOCK_NONBLOCK));
            if (peer.get() < 0) {
                if (errno == EAGAIN || errno == EINTR || errno == ECONNABORTED) continue;
                throw std::runtime_error(std::strerror(errno));
            }
            if (length == sizeof(remote) && admitted(peer.get(), remote, allowed_local, policy) &&
                wire::configure_tcp(peer.get()))
                sessions.submit(std::move(peer));
        }
    } catch (const std::exception& err) {
        std::fprintf(stderr, "maya-expert-server: accept: %s\n", err.what());
    }
    sessions.stop();
}

wire::Socket make_listener(sockaddr_in6 target) {
    // Binding a wildcard socket keeps the listener alive when the link's
    // netdevice disappears (a USB4 cable unplugged, for example). Filter each accepted peer against its current scope.
    target.sin6_addr = in6addr_any;
    wire::Socket listener(socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, IPPROTO_TCP));
    const int enabled = 1;
    if (listener.get() < 0 ||
        setsockopt(listener.get(), SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled)) != 0 ||
        setsockopt(listener.get(), IPPROTO_IPV6, IPV6_V6ONLY, &enabled, sizeof(enabled)) != 0 ||
        ::bind(listener.get(), reinterpret_cast<const sockaddr*>(&target), sizeof(target)) != 0 ||
        listen(listener.get(), 8) != 0) throw std::runtime_error(std::strerror(errno));
    return listener;
}

void serve(const char* bind, const char* port, const char* weights, const char* manifest,
           bool prefill, bool segmented, const char* prefill_port, bool exl3, const wire::PeerPolicy& policy,
           const CacheOptions& cache) {
    sockaddr_in6 target{};
    if (!wire::address(target, bind, port))
        throw std::runtime_error(std::string("expected a link-local IPv6 address on ") + policy.shown_interface() +
                                 " and a valid port");
    sockaddr_in6 prefill_target{};
    if (prefill_port && (!wire::address(prefill_target, bind, prefill_port) ||
                         prefill_target.sin6_port == target.sin6_port))
        throw std::runtime_error("expected a separate valid prefill port");
    wire::Manifest map;
    if (!map.read(manifest)) throw std::runtime_error("invalid expert manifest");

    int device = -1;
    if (prefill || prefill_port) {
        hipDeviceProp_t properties{};
        check(hipGetDevice(&device));
        check(hipGetDeviceProperties(&properties, device));
        if (std::strncmp(properties.gcnArchName, "gfx1151", 7) != 0)
            throw std::runtime_error("prefill mode requires a gfx1151 worker");
    }
    Experts experts;
    if (exl3) {
        wire::NativeExl3 native(weights, wire::exl3_selection(map));
        experts.load_exl3(native, map);
    } else {
        const auto segments = segmented ? wire::read_weight_segments(weights) :
            std::vector<wire::WeightSegment>{{weights, {}}};
        experts.load(segments, map);
    }
    experts.init_table(map);
    // The expert cache: the store, and the slot table the last run left (its loads replayed from the store).
    wire::ExpertStore store;
    uint8_t* staging = nullptr;
    if (cache.store) {
        if (exl3) throw std::runtime_error("the expert cache holds MXFP4 experts only");
        store.open(cache.store, std::string(cache.store) + ".index");
        check(hipHostMalloc(reinterpret_cast<void**>(&staging), wire::expert_bytes, hipHostMallocDefault));
        std::fprintf(stderr, "Expert store %s\n", cache.store);
    }
    if (cache.state) {
        std::vector<wire::SlotEntry> saved(map.count);
        if (wire::read_slot_state(cache.state, map.digest, saved)) {
            if (!store.available()) throw std::runtime_error("a saved slot table needs --store");
            const auto current = experts.table();
            size_t replayed = 0;
            // (slots emptied first, so a saved expert's old slot never holds it twice)
            for (size_t slot = 0; slot < saved.size(); ++slot)
                if (!(saved[slot] == current[slot])) experts.empty_slot(uint32_t(slot), saved[slot].generation);
            for (size_t slot = 0; slot < saved.size(); ++slot) {
                if (saved[slot] == current[slot] || saved[slot].layer < 0) continue;
                const uint32_t status = experts.load_slot(uint32_t(slot), saved[slot].layer, saved[slot].expert,
                                                          saved[slot].generation, store, staging);
                if (status != wire::control_ok)
                    throw std::runtime_error(std::string("restoring the slot table: ") + wire::control_status_text(status));
                ++replayed;
            }
            std::fprintf(stderr, "Restored the saved slot table: %zu slots loaded from the store\n", replayed);
        } else if (std::ifstream(cache.state).good()) {
            std::fprintf(stderr, "warning: %s is not a slot table for this map; starting from the map\n", cache.state);
        }
    }
    report_power_level();
    // A prefill-only listener never uses the decode staging buffers.
    std::unique_ptr<PinnedIo> pinned;
    const char* pinned_option = wire::env("MAYA_DS4_EXPERT_SERVER_PINNED_IO");
    if (!prefill && pinned_option && std::strcmp(pinned_option, "1") == 0) {
        pinned = std::make_unique<PinnedIo>();
        std::fprintf(stderr, "Decode staging: pinned_io=1\n");
    }
    std::vector<wire::Pick> warm{{0, 0, 0, 1.0f}};
    std::vector<float> zero_storage(wire::dimension), output_storage(zero_storage.size());
    std::span<float> zero = zero_storage, output = output_storage;
    if (pinned) {
        zero = pinned->input(wire::dimension);
        output = pinned->output(wire::dimension);
        std::fill(zero.begin(), zero.end(), 0.f);
    }
    if (!experts.compute(1, warm, zero, output, prefill)) throw std::runtime_error("decode kernel warmup failed");

    if (prefill_port && !experts.compute(1, warm, zero, output, true))
        throw std::runtime_error("prefill kernel warmup failed");

    const in6_addr allowed_local = target.sin6_addr;
    auto listener = make_listener(target);
    wire::Socket prefill_listener;
    if (prefill_port) prefill_listener = make_listener(prefill_target);

    wire::Sessions prefill_sessions;
    std::mutex shared_compute;
    std::promise<hipError_t> prefill_device;
    std::jthread prefill_consumer;
    std::jthread prefill_acceptor;
    if (prefill_port) {
        prefill_acceptor = std::jthread([&](std::stop_token stop) {
            accept_peers(stop, prefill_listener, allowed_local, policy, prefill_sessions);
        });
        prefill_consumer = std::jthread([&] {
            const auto result = hipSetDevice(device);
            prefill_device.set_value(result);
            if (result != hipSuccess) return;
            while (auto peer = prefill_sessions.next())
                serve_peer(*peer, experts, map, true, &shared_compute);
        });
        check(prefill_device.get_future().get());
        std::fprintf(stderr, "Prefill ready on [%s%%%s]:%s\n", bind, policy.shown_interface(), prefill_port);
    }
    // The expert cache's control connection (the newest one wins, as on the other ports).
    wire::Socket control_listener;
    wire::Sessions control_sessions;
    std::jthread control_acceptor, control_consumer;
    if (cache.control_port) {
        sockaddr_in6 control_target{};
        if (!wire::address(control_target, bind, cache.control_port) || control_target.sin6_port == target.sin6_port ||
            (prefill_port && control_target.sin6_port == prefill_target.sin6_port))
            throw std::runtime_error("expected a separate valid control port");
        if (!store.available()) throw std::runtime_error("--control-port needs --store");
        control_listener = make_listener(control_target);
        int control_device = 0;
        check(hipGetDevice(&control_device));
        control_acceptor = std::jthread([&](std::stop_token stop) {
            accept_peers(stop, control_listener, allowed_local, policy, control_sessions);
        });
        control_consumer = std::jthread([&, control_device] {
            if (hipSetDevice(control_device) != hipSuccess) return;
            while (auto peer = control_sessions.next())
                serve_control(*peer, experts, map, store, cache.state, staging);
        });
        std::fprintf(stderr, "Expert cache control ready on [%s%%%s]:%s\n", bind, policy.shown_interface(),
                     cache.control_port);
    }
    wire::Sessions sessions;
    std::jthread acceptor([&](std::stop_token stop) { accept_peers(stop, listener, allowed_local, policy, sessions); });
    std::fprintf(stderr, "Ready on [%s%%%s]:%s\n", bind, policy.shown_interface(), port);
    while (auto peer = sessions.next())
        serve_peer(*peer, experts, map, prefill, prefill_port ? &shared_compute : nullptr, pinned.get());
    throw std::runtime_error("TCP accept loop stopped");
}
void exl3_map(const char* pack, const char* selection) {
    const auto ids = wire::exl3_selection(selection);
    wire::NativeExl3 native(pack, ids);
    const auto digest = native.visit([](size_t, const auto&, const auto&) {});
    std::printf("%s\n", digest.c_str());
    for (size_t slot = 0; slot < ids.size(); ++slot)
        std::printf("%d %d %zu\n", ids[slot].layer, ids[slot].expert, slot);
}

// The core's scalar EXL3 decoder is independent of the device's grouped kernels.
void reference_expert(const wire::NativeExl3::Layout& layout, const std::vector<uint8_t>& blob,
                      int rows, const float* input, float weight, float* out) {
    constexpr int dim = wire::dimension, ff = wire::feed_forward;
    std::vector<float> inner(size_t(dim) * ff), gate(rows * ff), up(rows * ff), result(rows * dim);
    const auto mv = [&](int role, int k, int n, const float* x, float* y) {
        const auto offsets = layout.offsets[role];
        cpu::exl3_inner_k2(reinterpret_cast<const uint32_t*>(blob.data() + offsets[0]), n / 16,
                          k, n, layout.k2[role], 2, inner.data());
        for (int row = 0; row < rows; ++row)
            cpu::exl3_mv(inner.data(), reinterpret_cast<const uint16_t*>(blob.data() + offsets[1]),
                         reinterpret_cast<const uint16_t*>(blob.data() + offsets[2]), k, n, x + row * k, y + row * n);
    };
    mv(0, dim, ff, input, gate.data());
    mv(1, dim, ff, input, up.data());
    for (int i = 0; i < rows * ff; ++i) {
        const float g = std::min(gate[i], wire::swiglu_limit);
        gate[i] = g / (1.f + std::exp(-g)) * std::clamp(up[i], -wire::swiglu_limit, wire::swiglu_limit);
    }
    mv(2, ff, dim, gate.data(), result.data());
    for (int i = 0; i < rows * dim; ++i) out[i] += weight * result[i];
}

void check_exl3(const char* pack, const char* placement, bool gpu) {
    wire::Manifest map;
    if (!map.read(placement) || map.count > 8)
        throw std::runtime_error("the EXL3 correctness fixture needs one to eight experts");
    wire::NativeExl3 native(pack, wire::exl3_selection(map));
    std::unique_ptr<Experts> worker;
    if (gpu) {
        int device = 0;
        hipDeviceProp_t properties{};
        check(hipGetDevice(&device));
        check(hipGetDeviceProperties(&properties, device));
        std::fprintf(stderr, "Running isolated EXL3 decode fixture on %s\n", properties.gcnArchName);
        worker = std::make_unique<Experts>();
        worker->load_exl3(native, map);
    } else if (native.visit([](size_t, const auto&, const auto&) {}) != map.digest) {
        throw std::runtime_error("native EXL3 tensors do not match the placement digest");
    }

    std::vector<uint8_t> blob;
    for (size_t first = 0, end; first < map.count; first = end) {
        end = first + 1;
        const auto& layout = native.layouts()[first];
        while (end < map.count && native.layouts()[end].k2 == layout.k2 && end - first < 2) ++end;
        for (const int rows : {1, 4}) {
            std::vector<float> input(rows * wire::dimension), reference(input.size()), output(input.size());
            for (size_t i = 0; i < input.size(); ++i)
                input[i] = .12f * std::sin(float(i) * .0123f) + .07f * std::cos(float(i) * .025f);
            std::vector<wire::Pick> picks;
            for (size_t slot = first; slot < end; ++slot) {
                native.read(slot, blob);
                const float weight = slot == first ? .625f : .375f;
                reference_expert(layout, blob, rows, input.data(), weight, reference.data());
                for (int row = 0; row < rows; ++row)
                    picks.push_back({uint32_t(slot), uint32_t(row), uint32_t((slot - first) * 3), weight});
            }
            if (worker && !worker->compute(rows, picks, input, output, false))
                throw std::runtime_error("device rejected EXL3 correctness fixture");
            const auto verify = [&](const char* phase) {
                float peak = 0.f, max_diff = 0.f;
                for (size_t i = 0; i < reference.size(); ++i) {
                    if (!std::isfinite(reference[i]) || (worker && !std::isfinite(output[i])))
                        throw std::runtime_error("nonfinite EXL3 fixture output");
                    peak = std::max(peak, std::abs(reference[i]));
                    if (worker) max_diff = std::max(max_diff, std::abs(reference[i] - output[i]));
                }
                std::printf("phase=%s slots=%zu-%zu K2=%d/%d/%d rows=%d reference_max=%.7g max_diff=%.7g\n",
                            phase, first, end - 1, layout.k2[0], layout.k2[1], layout.k2[2], rows, peak, max_diff);
                if (!(peak > 0.f) || max_diff > .003f * peak)
                    throw std::runtime_error("EXL3 fixture exceeds the reference tolerance");
            };
            verify(worker ? "decode" : "reference");
            if (worker) {
                if (!worker->compute(rows, picks, input, output, true))
                    throw std::runtime_error("device rejected EXL3 prompt fixture");
                verify("prefill");
            }
        }
    }
}
}  // namespace

int main(int argc, char** argv) {
    if (argc == 4) {
        try {
            if (std::strcmp(argv[1], "--exl3-map") == 0) {
                exl3_map(argv[2], argv[3]);
                return 0;
            }
            if (std::strcmp(argv[1], "--check-exl3") == 0 || std::strcmp(argv[1], "--reference-exl3") == 0) {
                check_exl3(argv[2], argv[3], std::strcmp(argv[1], "--check-exl3") == 0);
                return 0;
            }
        } catch (const std::exception& error) {
            std::fprintf(stderr, "EXL3 fixture: %s\n", error.what());
            return 1;
        }
    }
    bool prefill = false, segmented = false, exl3 = false;
    const char* prefill_port = nullptr;
    CacheOptions cache;
    wire::PeerPolicy policy;
    bool interface_set = false;
    bool valid = argc >= 5;
    for (int i = 5; i < argc && valid; ++i) {
        if (std::strcmp(argv[i], "--prefill") == 0 && !prefill) prefill = true;
        else if (std::strcmp(argv[i], "--segments") == 0 && !segmented) segmented = true;
        else if (std::strcmp(argv[i], "--exl3") == 0 && !exl3) exl3 = true;
        else if (std::strcmp(argv[i], "--prefill-port") == 0 && !prefill_port && i + 1 < argc)
            prefill_port = argv[++i];
        else if (std::strcmp(argv[i], "--store") == 0 && !cache.store && i + 1 < argc) cache.store = argv[++i];
        else if (std::strcmp(argv[i], "--cache-state") == 0 && !cache.state && i + 1 < argc) cache.state = argv[++i];
        else if (std::strcmp(argv[i], "--control-port") == 0 && !cache.control_port && i + 1 < argc)
            cache.control_port = argv[++i];
        else if (std::strcmp(argv[i], "--interface") == 0 && !interface_set && i + 1 < argc)
            valid = interface_set = policy.set_interface(argv[++i]);
        else if (std::strcmp(argv[i], "--allow-peer") == 0 && i + 1 < argc)
            valid = policy.allow(argv[++i]);
        else valid = false;
    }
    if (!valid || (prefill && prefill_port) || (exl3 && segmented) || (exl3 && cache.store) ||
        (cache.control_port && !cache.store)) {
        std::fprintf(stderr, "usage: %s <bind-ipv6> <port> <expert-weights-or-list> <expert-map> "
                             "[--prefill | --prefill-port port] [--segments | --exl3]\n"
                             "       [--interface name] [--allow-peer link-local-ipv6]...\n"
                             "       [--store expert-store --control-port port [--cache-state file]]\n"
                             "       %s --exl3-map <native-index-dir> <selection-tsv>\n"
                             "       %s --check-exl3|--reference-exl3 <native-index-dir> <expert-map>\n",
                     argv[0], argv[0], argv[0]);
        return 2;
    }
    if (const auto problem = policy.problem(); !problem.empty()) {
        std::fprintf(stderr, "maya-expert-server: %s\n", problem.c_str());
        return 2;
    }
    try {
        serve(argv[1], argv[2], argv[3], argv[4], prefill, segmented, prefill_port, exl3, policy, cache);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "maya-expert-server: %s\n", error.what());
        return 1;
    }
}
