// Linux link-local TCP transport for DeepSeek MXFP4 decode expert jobs.
#pragma once

#ifdef __linux__
#include <arpa/inet.h>
#include <net/if.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <future>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "ds4_expert_server_cache.hpp"
#include "ds4_expert_server_env.hpp"
#include "ds4_expert_server_link.hpp"
#include "ds4_expert_server_metrics.hpp"

namespace maya::ds4::expert_server {
static_assert(std::endian::native == std::endian::little);
using Clock = std::chrono::steady_clock;

inline constexpr int dimension = 5120, feed_forward = 2304, max_rows = 16, picks_per_row = 6;
inline constexpr int layers = 40, experts = 384;
inline constexpr float swiglu_limit = 10.0f;
inline constexpr char exl3_decode_mode = 'X', exl3_prefill_mode = 'Y';
inline constexpr bool is_prefill(char mode) { return mode == 'P' || mode == exl3_prefill_mode; }
inline constexpr uint32_t magic = 0x31505255;
inline constexpr size_t matrix_bytes = size_t(dimension) * feed_forward / 32 * 17;
inline constexpr size_t expert_bytes = 3 * matrix_bytes;

struct Pick { uint32_t slot, row, original_pick; float weight; };
struct Request { uint32_t tag, sequence, rows, picks; };
struct Reply { uint32_t sequence, rows; uint64_t worker_ns; };
static_assert(sizeof(Pick) == 16 && sizeof(Request) == 16 && sizeof(Reply) == 16);

struct Manifest {
    std::string digest;
    std::array<int, layers * experts> slots{};
    size_t count = 0;

    bool read(const char* path) {
        std::ifstream source(path);
        if (!(source >> digest) || digest.size() != 64 ||
            digest.find_first_not_of("0123456789abcdef") != std::string::npos) return false;
        slots.fill(-1);
        count = 0;
        std::string line;
        std::getline(source, line);
        if (line.find_first_not_of(" \t\r") != std::string::npos) return false;
        while (std::getline(source, line)) {
            std::istringstream row(line);
            int layer, expert, slot;
            std::string extra;
            if (!(row >> layer >> expert >> slot) || row >> extra ||
                layer < 0 || layer >= layers || expert < 0 || expert >= experts ||
                slot < 0 || size_t(slot) != count || slots[layer * experts + expert] != -1) return false;
            slots[layer * experts + expert] = slot;
            ++count;
        }
        return source.eof() && !source.bad() && count != 0;
    }
};

inline bool address(sockaddr_in6& target, const char* peer, const char* port) {
    char* tail = nullptr;
    const long number = std::strtol(port, &tail, 10);
    if (tail == port || *tail || number <= 0 || number > 65535) return false;
    target = {};
    target.sin6_family = AF_INET6;
    target.sin6_port = htons(static_cast<uint16_t>(number));
    return inet_pton(AF_INET6, peer, &target.sin6_addr) == 1 && IN6_IS_ADDR_LINKLOCAL(&target.sin6_addr);
}

inline bool configure_tcp(int fd) {
    const int on = 1, idle = 2, interval = 1, probes = 3, timeout_ms = 5000;
    return setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on)) == 0 &&
           setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on)) == 0 &&
           setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle)) == 0 &&
           setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval)) == 0 &&
           setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &probes, sizeof(probes)) == 0 &&
           setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &timeout_ms, sizeof(timeout_ms)) == 0;
}

class Socket {
public:
    explicit Socket(int fd = -1) : fd_(fd) {}
    Socket(Socket&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Socket& operator=(Socket&& other) noexcept {
        if (this != &other) reset(std::exchange(other.fd_, -1));
        return *this;
    }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    ~Socket() { reset(); }

    int get() const { return fd_; }
    void reset(int fd = -1) {
        if (fd_ >= 0) close(fd_);
        fd_ = fd;
    }
    bool ready(short flags, Clock::time_point deadline, bool* timed_out = nullptr) const {
        for (;;) {
            timespec remaining{};
            if (deadline != Clock::time_point::max()) {
                const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - Clock::now()).count();
                if (ns <= 0) {
                    if (timed_out) *timed_out = true;
                    return false;
                }
                remaining = {time_t(ns / 1000000000), long(ns % 1000000000)};
            }
            pollfd endpoint{fd_, flags, 0};
            const int found = ppoll(&endpoint, 1,
                                    deadline == Clock::time_point::max() ? nullptr : &remaining, nullptr);
            if (found > 0) return (endpoint.revents & flags) != 0;
            if (found == 0 && timed_out) *timed_out = true;
            if (found == 0 || errno != EINTR) return false;
        }
    }
    bool read(void* data, size_t bytes, Clock::time_point deadline, bool* timed_out = nullptr) const {
        return transfer(static_cast<char*>(data), bytes, false, deadline, timed_out);
    }
    bool write(const void* data, size_t bytes, Clock::time_point deadline, bool* timed_out = nullptr) const {
        return transfer(const_cast<char*>(static_cast<const char*>(data)), bytes, true, deadline, timed_out);
    }

private:
    bool transfer(char* data, size_t size, bool send_data, Clock::time_point deadline, bool* timed_out) const {
        while (size) {
            // A buffered answer can be consumed immediately even after local work ran past the wait deadline.
            const ssize_t done = send_data ? send(fd_, data, size, MSG_DONTWAIT | MSG_NOSIGNAL)
                                           : recv(fd_, data, size, MSG_DONTWAIT);
            if (done > 0) {
                data += done;
                size -= size_t(done);
                continue;
            }
            if (done == 0) return false;
            if (Clock::now() >= deadline) {
                if (timed_out) *timed_out = true;
                return false;
            }
            if (errno == EINTR) continue;
            if ((errno != EAGAIN && errno != EWOULDBLOCK) ||
                !ready(send_data ? POLLOUT : POLLIN, deadline, timed_out)) return false;
        }
        return true;
    }
    int fd_;
};

inline bool accept_placement(const Socket& stream, std::string_view expected, char mode) {
    std::array<char, 64> digest{};
    const auto deadline = Clock::now() + std::chrono::seconds(2);
    return stream.read(digest.data(), digest.size(), deadline) &&
           std::string_view(digest.data(), digest.size()) == expected &&
           stream.write(&mode, 1, deadline);
}

#if defined(MAYA_DS4_SPIN_DIAGNOSTICS)
struct WorkerDiagnostics {
    std::atomic<const char*> stage{"disabled"};
    std::atomic<uint32_t> sequence{0}, rows{0};
    std::atomic<bool> connected{false}, pending{false}, reconnecting{false};
    std::atomic<uint64_t> losses{0}, restores{0}, retry_after_ns{0}, next_backoff_ms{0};
};
#endif

class Worker {
public:
    using Pick = expert_server::Pick;
    static constexpr int dimension = expert_server::dimension, feed_forward = expert_server::feed_forward;
    static constexpr int max_rows = expert_server::max_rows, picks_per_row = expert_server::picks_per_row;
    static constexpr float swiglu_limit = expert_server::swiglu_limit;

    Worker() = default;
    void set_metrics(LinkMetrics& metrics) { metrics_ = &metrics; }
#if defined(MAYA_DS4_SPIN_DIAGNOSTICS)
    void set_diagnostics(WorkerDiagnostics* diagnostics) { diagnostics_ = diagnostics; }
#endif
    // Used by the transport test with an already connected socket.
    explicit Worker(int fd, char mode = 'K') : socket_(fd), mode_(mode) {}

    bool open(const char* peer, const char* port, const char* map,
              const char* timeout_option = "MAYA_DS4_EXPERT_SERVER_TIMEOUT_US", char mode = 'K') {
        sockaddr_in6 target{};
        Manifest manifest;
        if (!peer || !port || !map || !address(target, peer, port) || !manifest.read(map)) return false;
        const char* link = env("MAYA_DS4_EXPERT_SERVER_INTERFACE");
        if (link && !valid_interface(link)) {
            std::fprintf(stderr, "ds4: MAYA_DS4_EXPERT_SERVER_INTERFACE is not an interface name\n");
            return false;
        }
        interface_ = link ? link : default_interface;
        long timeout = is_prefill(mode) ? 24000 : 12000;
        if (const char* configured = env(timeout_option)) {
            char* tail = nullptr;
            timeout = std::strtol(configured, &tail, 10);
            if (tail == configured || *tail || timeout < 100 || timeout > 100000) return false;
        }
        return open_endpoint(target, std::move(manifest), std::chrono::microseconds(timeout), mode);
    }

    // Also used by the TCP loopback fixture with an already scoped address.
    bool open_endpoint(sockaddr_in6 target, Manifest manifest,
                       std::chrono::microseconds timeout, char mode = 'K') {
        target_ = target;
        manifest_ = std::move(manifest);
        timeout_ = timeout;
        mode_ = mode;
        observe("startup-handshake");
        if (link_ready()) socket_ = connect_stream(target_, interface_, manifest_.digest, mode_);
        if (!available()) schedule_retry();
        if (metrics_) metrics_->connected.store(available(), std::memory_order_relaxed);
        observe(available() ? "idle" : "backoff");
        return available();
    }

    // Called between jobs. A failed or slow handshake runs independently
    // so its own phase can keep serving local work and the other phase can
    // keep using its healthy connection.
    void refresh() {
        using namespace std::chrono_literals;
        if (available() || target_.sin6_family != AF_INET6) return;
        if (reconnect_.valid()) {
            if (reconnect_.wait_for(0ms) != std::future_status::ready) return;
            socket_ = reconnect_.get();
            if (available()) {
                std::fprintf(stderr, "ds4: expert server %s connection restored (restores=%llu losses=%llu)\n", phase(),
                             static_cast<unsigned long long>(++restores_),
                             static_cast<unsigned long long>(losses_));
                if (metrics_) {
                    metrics_->connected.store(1, std::memory_order_relaxed);
                    metrics_->restores.store(restores_, std::memory_order_relaxed);
                }
            } else {
                schedule_retry();
            }
            observe(available() ? "idle" : "backoff");
            return;
        }
        if (!link_ready() || Clock::now() < retry_after_) return;
        try {
            reconnect_ = std::async(std::launch::async, connect_stream, target_, interface_, manifest_.digest, mode_);
            observe("reconnect");
        } catch (const std::system_error&) {
            schedule_retry();
        }
    }

    bool available() const { return socket_.get() >= 0; }
    // The server's slot for an expert (-1: not held). With the expert cache (ds4_expert_server_cache.hpp) the value
    // also carries the slot's generation; callers treat it as an identifier.
    int slot(int layer, int expert) const {
        if (!available() || layer < 0 || layer >= layers || expert < 0 || expert >= experts) return -1;
        return table_ ? table_->get(layer, expert) : manifest_.slots[layer * experts + expert];
    }
    const Manifest& manifest() const { return manifest_; }
    // The expert cache's table in place of the map's fixed slots; a stale reply counts into `stale`.
    void set_table(const SlotTable* table, std::atomic<uint64_t>* stale) {
        table_ = table;
        stale_ = stale;
    }

    bool begin(uint32_t seq, const std::vector<Pick>& picks, const std::vector<int>& indices,
               const float* input, int stride) {
        if (!available() || pending_ || indices.empty() || indices.size() > max_rows ||
            picks.empty() || picks.size() > indices.size() * picks_per_row || !input || stride < dimension) return false;
        observe("assemble");
        const Request header{magic, seq, uint32_t(indices.size()), uint32_t(picks.size())};
        const size_t pick_bytes = picks.size() * sizeof(Pick);
        const size_t row_bytes = dimension * sizeof(float);
        frame_.resize(sizeof(header) + pick_bytes + row_bytes * indices.size());
        std::memcpy(frame_.data(), &header, sizeof(header));
        std::memcpy(frame_.data() + sizeof(header), picks.data(), pick_bytes);
        char* destination = frame_.data() + sizeof(header) + pick_bytes;
        for (int row : indices) {
            const float* source = input + size_t(row) * stride;
            std::memcpy(destination, source, row_bytes);
            destination += row_bytes;
        }
        sequence_ = seq;
        rows_ = header.rows;
        deadline_ = Clock::now() + timeout_;
        const auto send_deadline = is_prefill(mode_) ? deadline_ :
            std::min(deadline_, Clock::now() + std::chrono::microseconds(250));
        observe("send");
        bool timed_out = false;
        if (!socket_.write(frame_.data(), frame_.size(), send_deadline, &timed_out)) return fail("send", timed_out);
        if (metrics_) metrics_->sent.fetch_add(1, std::memory_order_relaxed);
        pending_ = true;
        observe("await-reply");
        return true;
    }

    bool finish(std::vector<float>& result) {
        if (!available() || !pending_) return false;
        Reply reply{};
        bool timed_out = false;
        observe("read-header");
        if (!socket_.read(&reply, sizeof(reply), deadline_, &timed_out)) return fail("header", timed_out);
        if (table_ && reply.sequence == sequence_ && reply.rows == 0) {
            // (the expert cache: a pick named a slot generation the server no longer holds; the caller computes the
            //  picks itself and the manager re-reads the server's table)
            pending_ = false;
            if (stale_) stale_->fetch_add(1, std::memory_order_relaxed);
            observe("idle");
            return false;
        }
        if (reply.sequence != sequence_ || reply.rows != rows_) return fail("reply identity");
        result.resize(size_t(rows_) * dimension);
        observe("read-payload");
        if (!socket_.read(result.data(), result.size() * sizeof(float), deadline_, &timed_out))
            return fail("payload", timed_out);
        if (!std::all_of(result.begin(), result.end(), [](float v) { return std::isfinite(v); }))
            return fail("non-finite reply");
        pending_ = false;
        if (metrics_) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                Clock::now() - (deadline_ - timeout_)).count();
            metrics_->reply(elapsed, reply.worker_ns);
        }
        if (good_replies_ < replies_to_reset && ++good_replies_ == replies_to_reset)
            backoff_ = initial_backoff;
        observe("idle");
        return true;
    }

    // (also the expert cache's control connection, ds4_expert_server_cache_link.hpp)
    static Socket connect_stream(sockaddr_in6 target, std::string link, const std::string& digest, char mode) {
        if (IN6_IS_ADDR_LINKLOCAL(&target.sin6_addr)) {
            target.sin6_scope_id = if_nametoindex(link.c_str());
            if (!target.sin6_scope_id) return Socket{};
        }
        Socket stream(socket(AF_INET6, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_TCP));
        const int fd = stream.get();
        if (fd < 0) return Socket{};
        const int bytes = 1 << 20;
        if (!configure_tcp(fd) ||
            setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &bytes, sizeof(bytes)) != 0 ||
            setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bytes, sizeof(bytes)) != 0) return Socket{};
        const auto deadline = Clock::now() + std::chrono::seconds(2);
        if (connect(fd, reinterpret_cast<sockaddr*>(&target), sizeof(target)) != 0) {
            if (errno != EINPROGRESS || !stream.ready(POLLOUT, deadline)) return Socket{};
            int error = 0;
            socklen_t length = sizeof(error);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) != 0 || error) return Socket{};
        }
        char reply = 0;
        if (!stream.write(digest.data(), digest.size(), deadline) ||
            !stream.read(&reply, 1, deadline) || reply != mode) return Socket{};
        return stream;
    }

private:
    bool link_ready() {
        if (!IN6_IS_ADDR_LINKLOCAL(&target_.sin6_addr)) return true;
        const auto now = Clock::now();
        if (now < next_link_probe_) return carrier_;
        next_link_probe_ = now + std::chrono::milliseconds(100);
        const unsigned index = if_nametoindex(interface_.c_str());
        bool carrier = index != 0;
        if (carrier) {
            const std::string path = "/sys/class/net/" + interface_ + "/carrier";
            Socket status(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
            char up = 0;
            if (status.get() >= 0) carrier = ::read(status.get(), &up, 1) == 1 && up == '1';
        }
        // Start a new handshake promptly when the link comes back. Ordinary
        // handshake or frame failures on a stable link retain the R2 backoff.
        if (carrier && (!carrier_ || index != link_index_)) retry_after_ = now;
        carrier_ = carrier;
        link_index_ = index;
        return carrier;
    }

    const char* phase() const { return is_prefill(mode_) ? "prefill" : "decode"; }

    void schedule_retry() {
        retry_after_ = Clock::now() + backoff_;
        backoff_ = std::min(2 * backoff_, std::chrono::milliseconds(30000));
        observe("backoff");
    }

    void observe([[maybe_unused]] const char* stage) {
#if defined(MAYA_DS4_SPIN_DIAGNOSTICS)
        if (!diagnostics_) return;
        diagnostics_->sequence.store(sequence_, std::memory_order_relaxed);
        diagnostics_->rows.store(rows_, std::memory_order_relaxed);
        diagnostics_->connected.store(available(), std::memory_order_relaxed);
        diagnostics_->pending.store(pending_, std::memory_order_relaxed);
        diagnostics_->reconnecting.store(reconnect_.valid(), std::memory_order_relaxed);
        diagnostics_->losses.store(losses_, std::memory_order_relaxed);
        diagnostics_->restores.store(restores_, std::memory_order_relaxed);
        diagnostics_->retry_after_ns.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
            retry_after_.time_since_epoch()).count(), std::memory_order_relaxed);
        diagnostics_->next_backoff_ms.store(backoff_.count(), std::memory_order_relaxed);
        diagnostics_->stage.store(stage, std::memory_order_release);
#endif
    }

    bool fail(const char* stage, bool timed_out = false) {
        std::fprintf(stderr, "ds4: expert server %s fallback seq=%u rows=%u stage=%s losses=%llu restores=%llu\n",
                     phase(), sequence_, rows_, stage, static_cast<unsigned long long>(++losses_),
                     static_cast<unsigned long long>(restores_));
        if (metrics_) {
            metrics_->connected.store(0, std::memory_order_relaxed);
            metrics_->losses.store(losses_, std::memory_order_relaxed);
            metrics_->failed.fetch_add(1, std::memory_order_relaxed);
            if (timed_out) metrics_->timeouts.fetch_add(1, std::memory_order_relaxed);
        }
        socket_.reset();
        pending_ = false;
        good_replies_ = 0;
        schedule_retry();
        return false;
    }

    static constexpr std::chrono::milliseconds initial_backoff{250};
    static constexpr unsigned replies_to_reset = 32;
#if defined(MAYA_DS4_SPIN_DIAGNOSTICS)
    WorkerDiagnostics* diagnostics_ = nullptr;
#endif
    LinkMetrics* metrics_ = nullptr;
    Socket socket_;
    Manifest manifest_;
    const SlotTable* table_ = nullptr;
    std::atomic<uint64_t>* stale_ = nullptr;
    sockaddr_in6 target_{};
    std::future<Socket> reconnect_;
    Clock::time_point retry_after_{}, next_link_probe_{};
    std::string interface_ = default_interface;
    unsigned link_index_ = 0;
    bool carrier_ = false;
    std::chrono::milliseconds backoff_{initial_backoff};
    unsigned good_replies_ = 0;
    uint64_t losses_ = 0, restores_ = 0;
    bool pending_ = false;
    char mode_ = 'K';
    uint32_t sequence_ = 0, rows_ = 0;
    std::chrono::microseconds timeout_{12000};
    Clock::time_point deadline_{};
    std::vector<char> frame_;
};

enum class DecodeResult { local, remote, retry };

// Publish no remote values until the whole reply succeeds. If it fails,
// recompute the original CPU picks in their original order.
template <typename Picks, typename Compute, typename Merge>
DecodeResult complete_decode(Worker& worker, uint32_t seq, const std::vector<Pick>& remote,
                             const std::vector<int>& rows, const float* input, int stride,
                             const Picks& all, const Picks& local, Compute&& compute, Merge&& merge) {
    if (!worker.begin(seq, remote, rows, input, stride)) {
        compute(all);
        return DecodeResult::local;
    }
    compute(local);
    std::vector<float> result;
    if (!worker.finish(result)) {
        compute(all);
        return DecodeResult::retry;
    }
    merge(result);
    return DecodeResult::remote;
}
}  // namespace maya::ds4::expert_server
#endif
