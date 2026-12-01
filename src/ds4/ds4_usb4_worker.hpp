// Linux link-local TCP transport for DeepSeek MXFP4 decode expert jobs.
#pragma once

#ifdef __linux__
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace maya::ds4::usb4 {
static_assert(std::endian::native == std::endian::little);
using Clock = std::chrono::steady_clock;

inline constexpr int dimension = 5120, feed_forward = 2304, max_rows = 16, picks_per_row = 6;
inline constexpr int layers = 40, experts = 384;
inline constexpr float swiglu_limit = 10.0f;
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
    target.sin6_scope_id = if_nametoindex("thunderbolt0");
    return target.sin6_scope_id && inet_pton(AF_INET6, peer, &target.sin6_addr) == 1 &&
           IN6_IS_ADDR_LINKLOCAL(&target.sin6_addr);
}

class Socket {
public:
    explicit Socket(int fd = -1) : fd_(fd) {}
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    ~Socket() { reset(); }

    int get() const { return fd_; }
    void reset(int fd = -1) {
        if (fd_ >= 0) close(fd_);
        fd_ = fd;
    }
    bool ready(short flags, Clock::time_point deadline) const {
        for (;;) {
            timespec remaining{};
            if (deadline != Clock::time_point::max()) {
                const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - Clock::now()).count();
                if (ns <= 0) return false;
                remaining = {time_t(ns / 1000000000), long(ns % 1000000000)};
            }
            pollfd endpoint{fd_, flags, 0};
            const int found = ppoll(&endpoint, 1,
                                    deadline == Clock::time_point::max() ? nullptr : &remaining, nullptr);
            if (found > 0) return (endpoint.revents & flags) != 0;
            if (found == 0 || errno != EINTR) return false;
        }
    }
    bool read(void* data, size_t bytes, Clock::time_point deadline) const {
        return transfer(static_cast<char*>(data), bytes, false, deadline);
    }
    bool write(const void* data, size_t bytes, Clock::time_point deadline) const {
        return transfer(const_cast<char*>(static_cast<const char*>(data)), bytes, true, deadline);
    }

private:
    bool transfer(char* data, size_t size, bool send_data, Clock::time_point deadline) const {
        while (size) {
            // A buffered answer can be consumed immediately even after local work ran past the wait deadline.
            const ssize_t done = send_data ? send(fd_, data, size, MSG_DONTWAIT | MSG_NOSIGNAL)
                                           : recv(fd_, data, size, MSG_DONTWAIT);
            if (done > 0) {
                data += done;
                size -= size_t(done);
                continue;
            }
            if (done == 0 || Clock::now() >= deadline) return false;
            if (errno == EINTR) continue;
            if ((errno != EAGAIN && errno != EWOULDBLOCK) ||
                !ready(send_data ? POLLOUT : POLLIN, deadline)) return false;
        }
        return true;
    }
    int fd_;
};

class Worker {
public:
    using Pick = usb4::Pick;
    static constexpr int dimension = usb4::dimension, feed_forward = usb4::feed_forward;
    static constexpr int max_rows = usb4::max_rows, picks_per_row = usb4::picks_per_row;
    static constexpr float swiglu_limit = usb4::swiglu_limit;

    Worker() = default;
    // Used by the transport test with an already connected socket.
    explicit Worker(int fd) : socket_(fd) {}

    bool open(const char* peer, const char* port, const char* map,
              const char* timeout_option = "MAYA_DS4_USB4_TIMEOUT_US", char mode = 'K') {
        sockaddr_in6 target{};
        if (!peer || !port || !map || !address(target, peer, port) || !manifest_.read(map)) return false;
        prefill_ = mode == 'P';
        if (prefill_) timeout_ = std::chrono::microseconds(24000);
        if (const char* configured = std::getenv(timeout_option)) {
            char* tail = nullptr;
            const long value = std::strtol(configured, &tail, 10);
            if (tail == configured || *tail || value < 100 || value > 100000) return false;
            timeout_ = std::chrono::microseconds(value);
        }
        socket_.reset(socket(AF_INET6, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_TCP));
        const int fd = socket_.get();
        if (fd < 0) return false;
        const int enabled = 1, bytes = 1 << 20;
        if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled)) != 0 ||
            setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &bytes, sizeof(bytes)) != 0 ||
            setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bytes, sizeof(bytes)) != 0) return fail();
        const auto deadline = Clock::now() + std::chrono::seconds(2);
        if (connect(fd, reinterpret_cast<sockaddr*>(&target), sizeof(target)) != 0) {
            if (errno != EINPROGRESS || !socket_.ready(POLLOUT, deadline)) return fail();
            int error = 0;
            socklen_t length = sizeof(error);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) != 0 || error) return fail();
        }
        char reply = 0;
        if (!socket_.write(manifest_.digest.data(), manifest_.digest.size(), deadline) ||
            !socket_.read(&reply, 1, deadline) || reply != mode) return fail();
        return true;
    }

    bool available() const { return socket_.get() >= 0; }
    int slot(int layer, int expert) const {
        return available() && layer >= 0 && layer < layers && expert >= 0 && expert < experts
            ? manifest_.slots[layer * experts + expert] : -1;
    }

    bool begin(uint32_t seq, const std::vector<Pick>& picks, const std::vector<int>& indices,
               const float* input, int stride) {
        if (!available() || pending_ || indices.empty() || indices.size() > max_rows ||
            picks.empty() || picks.size() > indices.size() * picks_per_row || !input || stride < dimension) return false;
        const Request header{magic, seq, uint32_t(indices.size()), uint32_t(picks.size())};
        const size_t pick_bytes = picks.size() * sizeof(Pick);
        frame_.resize(sizeof(header) + pick_bytes + sizeof(float) * dimension * indices.size());
        std::memcpy(frame_.data(), &header, sizeof(header));
        std::memcpy(frame_.data() + sizeof(header), picks.data(), pick_bytes);
        char* destination = frame_.data() + sizeof(header) + pick_bytes;
        for (int row : indices) {
            std::memcpy(destination, input + size_t(row) * stride, dimension * sizeof(float));
            destination += dimension * sizeof(float);
        }
        sequence_ = seq;
        rows_ = header.rows;
        deadline_ = Clock::now() + timeout_;
        const auto send_deadline = prefill_ ? deadline_ :
            std::min(deadline_, Clock::now() + std::chrono::microseconds(250));
        if (!socket_.write(frame_.data(), frame_.size(), send_deadline)) return fail("send");
        pending_ = true;
        return true;
    }

    bool finish(std::vector<float>& result) {
        if (!available() || !pending_) return false;
        Reply reply{};
        if (!socket_.read(&reply, sizeof(reply), deadline_)) return fail("header");
        if (reply.sequence != sequence_ || reply.rows != rows_) return fail("reply identity");
        result.resize(size_t(rows_) * dimension);
        if (!socket_.read(result.data(), result.size() * sizeof(float), deadline_)) return fail("payload");
        if (!std::all_of(result.begin(), result.end(), [](float v) { return std::isfinite(v); }))
            return fail("non-finite reply");
        pending_ = false;
        return true;
    }

private:
    bool fail(const char* stage = nullptr) {
        if (stage) std::fprintf(stderr, "ds4: USB4 %s fallback seq=%u rows=%u stage=%s\n",
                                prefill_ ? "prefill" : "decode", sequence_, rows_, stage);
        socket_.reset();
        pending_ = false;
        return false;
    }
    Socket socket_;
    Manifest manifest_;
    bool pending_ = false, prefill_ = false;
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
}  // namespace maya::ds4::usb4
#endif
