#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <limits>
#include <string>

namespace maya::ds4::expert_server {

struct LinkMetrics {
    std::atomic<int> connected{-1};
    std::atomic<uint64_t> sent{0}, answered{0}, failed{0}, timeouts{0}, losses{0}, restores{0};

    // Recent successful frames. Store each latency and worker time in one
    // atomic so STAT can sample while the lane is receiving another reply.
    std::array<std::atomic<uint64_t>, 128> latency{};

    void reply(uint64_t elapsed_us, uint64_t worker_ns) {
        constexpr auto limit = uint64_t(std::numeric_limits<uint32_t>::max());
        const uint64_t at = answered.load(std::memory_order_relaxed);
        latency[at % latency.size()].store((std::clamp(elapsed_us, uint64_t{1}, limit) << 32) |
                                          std::min(worker_ns / 1000, limit), std::memory_order_relaxed);
        answered.store(at + 1, std::memory_order_relaxed);
    }

    std::string fields(const std::string& prefix) const {
        const auto field = [&](const char* name, auto value) {
            return " " + prefix + name + "=" + std::to_string(value);
        };
        return field("connected", connected.load(std::memory_order_relaxed)) +
               field("sent", sent.load(std::memory_order_relaxed)) +
               field("answered", answered.load(std::memory_order_relaxed)) +
               field("failed", failed.load(std::memory_order_relaxed)) +
               field("timeouts", timeouts.load(std::memory_order_relaxed)) +
               field("losses", losses.load(std::memory_order_relaxed)) +
               field("restores", restores.load(std::memory_order_relaxed));
    }

    std::string timing_fields() const {
        std::array<uint32_t, 128> rtt{}, service{};
        size_t n = 0;
        for (const auto& sample : latency) {
            const uint64_t value = sample.load(std::memory_order_relaxed);
            if (value == 0) continue;
            rtt[n] = uint32_t(value >> 32);
            service[n++] = uint32_t(value);
        }
        if (!n) return {};
        std::sort(rtt.begin(), rtt.begin() + n);
        std::sort(service.begin(), service.begin() + n);
        return " expert_server_rtt_p50_ms=" + std::to_string(rtt[(n - 1) / 2] / 1000.) +
               " expert_server_rtt_p95_ms=" + std::to_string(rtt[(95 * n + 99) / 100 - 1] / 1000.) +
               " expert_server_worker_p50_ms=" + std::to_string(service[(n - 1) / 2] / 1000.);
    }
};

}  // namespace maya::ds4::expert_server
