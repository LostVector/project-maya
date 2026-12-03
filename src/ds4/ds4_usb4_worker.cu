#include "ds4_usb4_worker.hpp"
#include "ds4_usb4_sessions.hpp"

#include "ds4_gguf.cuh"
#include "ds4_kernels.cuh"

#include "ds4_usb4_weights.hpp"

#include <memory>
#include <stdexcept>
#include <thread>

namespace {
namespace gg = maya::ds4::gguf;
namespace wire = maya::ds4::usb4;
using namespace std::chrono_literals;

void check(cudaError_t result) {
    if (result != cudaSuccess) throw std::runtime_error(cudaGetErrorString(result));
}

struct Stream {
    cudaStream_t handle{};
    Stream() { check(cudaStreamCreate(&handle)); }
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

class Experts {
    static constexpr int stride = 8;
    static constexpr int entries = wire::max_rows * stride;
    static constexpr int activations = wire::max_rows * wire::dimension;
    static constexpr size_t experts_per_slab = 32;

    Stream stream_;
    std::vector<std::unique_ptr<Device<uint8_t>>> slabs_;
    std::vector<uint8_t*> resident_;
    Device<unsigned long long> plan_{entries}, groups_{entries};
    Device<int> starts_{entries + 1}, indices_{entries}, count_{1}, input_rows_{entries}, output_rows_{entries};
    Device<uint16_t> prefill_hidden_{entries * wire::feed_forward};
    Device<float> scales_{entries}, input_{activations}, hidden_{entries * wire::feed_forward},
        partial_{entries * wire::dimension}, output_{activations};

public:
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

    bool compute(uint32_t rows, std::vector<wire::Pick>& picks,
                 const std::vector<float>& input, std::vector<float>& output, bool prefill) {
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
        args.lay.fmt = gg::kFmtMXFP4;
        for (int role = 0; role < 3; ++role) args.lay.trellis[role] = role * wire::matrix_bytes;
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
            gg::resident_prefill(set, input_.data, input_rows_.data, prefill_hidden_.data, partial_.data, stream);
            check(cudaMemsetAsync(output_.data, 0, output.size() * sizeof(float), stream));
            maya::ds4::moe_combine(output_.data, partial_.data, output_rows_.data, scales_.data,
                                  rows, wire::picks_per_row, 0, index_count, wire::dimension, stream);
        } else if (!gg::win_experts(args, stream, /*cpu_order=*/true))
            throw std::runtime_error("remote decode kernel rejected the expert job");
        check(cudaMemcpyAsync(output.data(), output_.data, output.size() * sizeof(float),
                              cudaMemcpyDeviceToHost, stream));
        check(cudaStreamSynchronize(stream));
        return gg::launch_errors() == 0;
    }
};

void serve_peer(const wire::Socket& socket, Experts& experts, const wire::Manifest& map,
                bool prefill, std::mutex* shared_compute = nullptr) {
    if (!wire::accept_placement(socket, map.digest, prefill ? 'P' : 'K')) return;

    std::vector<wire::Pick> picks;
    std::vector<float> input, output;
    // Keep an idle session until TCP closes it or a newer session supersedes it.
    while (socket.ready(POLLIN, wire::Clock::time_point::max())) {
        wire::Request request{};
        const auto deadline = wire::Clock::now() + 2s;
        if (!socket.read(&request, sizeof(request), deadline) || request.tag != wire::magic ||
            request.rows == 0 || request.rows > wire::max_rows || request.picks == 0 ||
            request.picks > request.rows * wire::picks_per_row) return;
        picks.resize(request.picks);
        input.resize(size_t(request.rows) * wire::dimension);
        output.resize(input.size());
        if (!socket.read(picks.data(), picks.size() * sizeof(wire::Pick), deadline) ||
            !socket.read(input.data(), input.size() * sizeof(float), deadline)) return;
        const auto start = wire::Clock::now();
        // Both listeners use session-local buffers and share the device buffers and weights.
        std::unique_lock<std::mutex> compute_lock;
        if (shared_compute) compute_lock = std::unique_lock(*shared_compute);
        if (!experts.compute(request.rows, picks, input, output, prefill)) return;
        if (compute_lock.owns_lock()) compute_lock.unlock();
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(wire::Clock::now() - start).count();
        const wire::Reply reply{request.sequence, request.rows, uint64_t(elapsed)};
        if (!socket.write(&reply, sizeof(reply), deadline) ||
            !socket.write(output.data(), output.size() * sizeof(float), deadline)) return;
    }
}

bool from_thunderbolt(int fd, const sockaddr_in6& peer, const in6_addr& required_local) {
    if (peer.sin6_family != AF_INET6 || !IN6_IS_ADDR_LINKLOCAL(&peer.sin6_addr)) return false;
    sockaddr_in6 local{};
    socklen_t length = sizeof(local);
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&local), &length) != 0 ||
        length != sizeof(local) || local.sin6_family != AF_INET6 ||
        std::memcmp(&local.sin6_addr, &required_local, sizeof(required_local)) != 0) return false;
    const unsigned index = local.sin6_scope_id ? local.sin6_scope_id : peer.sin6_scope_id;
    char name[IF_NAMESIZE];
    return index && if_indextoname(index, name) && std::string_view(name).starts_with("thunderbolt");
}

void accept_peers(std::stop_token stop, const wire::Socket& listener, const in6_addr& allowed_local,
                  wire::Sessions& sessions) {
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
            if (length == sizeof(remote) && from_thunderbolt(peer.get(), remote, allowed_local) &&
                wire::configure_tcp(peer.get()))
                sessions.submit(std::move(peer));
        }
    } catch (const std::exception& err) {
        std::fprintf(stderr, "maya-ds4-tcp-worker: accept: %s\n", err.what());
    }
    sessions.stop();
}

wire::Socket make_listener(sockaddr_in6 target) {
    // Binding a wildcard socket keeps the listener alive when the USB4
    // netdevice disappears. Filter each accepted peer against its current scope.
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

void serve(const char* bind, const char* port, const char* weights, const char* manifest, bool prefill, bool segmented, const char* prefill_port) {
    sockaddr_in6 target{};
    if (!wire::address(target, bind, port))
        throw std::runtime_error("expected a link-local IPv6 address on thunderbolt0 and a valid port");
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
    const auto segments = segmented ? wire::read_weight_segments(weights) :
        std::vector<wire::WeightSegment>{{weights, {}}};
    experts.load(segments, map);
    std::vector<wire::Pick> warm{{0, 0, 0, 1.0f}};
    std::vector<float> zero(wire::dimension), output(zero.size());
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
            accept_peers(stop, prefill_listener, allowed_local, prefill_sessions);
        });
        prefill_consumer = std::jthread([&] {
            const auto result = hipSetDevice(device);
            prefill_device.set_value(result);
            if (result != hipSuccess) return;
            while (auto peer = prefill_sessions.next())
                serve_peer(*peer, experts, map, true, &shared_compute);
        });
        check(prefill_device.get_future().get());
        std::fprintf(stderr, "Prefill ready on [%s%%thunderbolt0]:%s\n", bind, prefill_port);
    }
    wire::Sessions sessions;
    std::jthread acceptor([&](std::stop_token stop) { accept_peers(stop, listener, allowed_local, sessions); });
    std::fprintf(stderr, "Ready on [%s%%thunderbolt0]:%s\n", bind, port);
    while (auto peer = sessions.next())
        serve_peer(*peer, experts, map, prefill, prefill_port ? &shared_compute : nullptr);
    throw std::runtime_error("TCP accept loop stopped");
}
}  // namespace

int main(int argc, char** argv) {
    bool prefill = false, segmented = false;
    const char* prefill_port = nullptr;
    bool valid = argc >= 5 && argc <= 8;
    for (int i = 5; i < argc && valid; ++i) {
        if (std::strcmp(argv[i], "--prefill") == 0 && !prefill) prefill = true;
        else if (std::strcmp(argv[i], "--segments") == 0 && !segmented) segmented = true;
        else if (std::strcmp(argv[i], "--prefill-port") == 0 && !prefill_port && i + 1 < argc)
            prefill_port = argv[++i];
        else valid = false;
    }
    if (!valid || (prefill && prefill_port)) {
        std::fprintf(stderr, "usage: %s <bind-ipv6> <port> <expert-weights-or-list> <expert-map> "
                             "[--prefill | --prefill-port port] [--segments]\n", argv[0]);
        return 2;
    }
    try {
        serve(argv[1], argv[2], argv[3], argv[4], prefill, segmented, prefill_port);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "maya-ds4-tcp-worker: %s\n", error.what());
        return 1;
    }
}
