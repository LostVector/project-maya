#pragma once

#include "ds4_expert_server_finish_time.hpp"
#include "ds4_expert_server_prefill_transport.hpp"

#include <bit>
#include <string_view>

namespace maya::ds4::expert_server {

inline bool tp1_enabled() {
    static const bool enabled = [] {
        const char* value = expert_server::env("MAYA_DS4_EXPERT_SERVER_TP1");
        return value && std::string_view(value) == "1";
    }();
    return enabled;
}

inline int tp1_cost(const char* name, int fallback, int minimum = 0) {
    const char* value = env(name);
    if (!value || !*value) return fallback;
    char* end = nullptr;
    const long parsed = std::strtol(value, &end, 10);
    return *end == '\0' && parsed >= minimum && parsed <= 1'000'000 ? int(parsed) : fallback;
}

struct Tp1DecodePolicy {
    int cpu_expert_us = 350;
    int cpu_repeat_us = 90;
    int expert_server_base_us = 175;
    int expert_server_expert_us = 90;
    int expert_server_repeat_us = 15;
    int min_gain_us = 30;

    static Tp1DecodePolicy environment() {
        return {
            tp1_cost("MAYA_DS4_EXPERT_SERVER_TP1_CPU_EXPERT_US", 350, 1),
            tp1_cost("MAYA_DS4_EXPERT_SERVER_TP1_CPU_REPEAT_US", 90),
            tp1_cost("MAYA_DS4_EXPERT_SERVER_TP1_DECODE_BASE_US", 175),
            tp1_cost("MAYA_DS4_EXPERT_SERVER_TP1_DECODE_EXPERT_US", 90),
            tp1_cost("MAYA_DS4_EXPERT_SERVER_TP1_DECODE_REPEAT_US", 15),
            tp1_cost("MAYA_DS4_EXPERT_SERVER_TP1_DECODE_MIN_GAIN_US", 30, 1)
        };
    }
};

struct Tp1DecodePick {
    int expert;
    int slot;
    int row;
};

// Picks are sorted by expert. Send each distinct expert as a unit so neither
// side pays its fixed cost twice, then price the actual compact wire rows.
inline std::vector<bool> balance_tp1(std::span<const Tp1DecodePick> picks, const Tp1DecodePolicy& policy) {
    struct Group {
        size_t begin;
        size_t end;
        unsigned rows;
    };
    std::vector<Group> remote;
    int all_experts = 0;
    for (size_t first = 0, end; first < picks.size(); first = end) {
        end = first;
        unsigned rows = 0;
        do {
            rows |= 1u << picks[end++].row;
        } while (end < picks.size() && picks[end].expert == picks[first].expert);
        ++all_experts;
        if (picks[first].slot >= 0) remote.push_back({first, end, rows});
    }
    std::stable_sort(remote.begin(), remote.end(), [](const auto& a, const auto& b) {
        return a.end - a.begin > b.end - b.begin;
    });
    const int all_picks = int(picks.size());
    const auto cpu_us = [&](int experts, int count) {
        return experts * policy.cpu_expert_us + (count - experts) * policy.cpu_repeat_us;
    };
    int best_us = cpu_us(all_experts, all_picks) - policy.min_gain_us;
    size_t best_groups = 0;
    int remote_picks = 0;
    unsigned rows = 0;
    for (size_t i = 0; i < remote.size(); ++i) {
        const auto& group = remote[i];
        const int experts = int(i + 1);
        remote_picks += int(group.end - group.begin);
        rows |= group.rows;
        const int expert_server_us = transport_us(std::popcount(rows), dimension * 2 * sizeof(float)) +
                           policy.expert_server_base_us + experts * policy.expert_server_expert_us +
                           (remote_picks - experts) * policy.expert_server_repeat_us;
        const int finish = std::max(expert_server_us, cpu_us(all_experts - experts, all_picks - remote_picks));
        if (finish <= best_us) {
            best_us = finish;
            best_groups = i + 1;
        }
    }
    std::vector<bool> take(picks.size());
    for (size_t i = 0; i < best_groups; ++i)
        std::fill(take.begin() + remote[i].begin, take.begin() + remote[i].end, true);
    return take;
}

}  // namespace maya::ds4::expert_server

namespace maya::ds4::expert_server_prefill {

inline const Policy& tp1_prefill_policy() {
    static const auto policy = [] {
        Policy value;
        value.copy_bytes_per_us = expert_server::tp1_cost("MAYA_DS4_EXPERT_SERVER_TP1_PP_COPY_BYTES_PER_US", 14340, 1);
        value.staging_us = expert_server::tp1_cost("MAYA_DS4_EXPERT_SERVER_TP1_PP_STAGING_US", 3500);
        value.max_remote_job_us = expert_server::tp1_cost("MAYA_DS4_EXPERT_SERVER_TP1_PP_ADMISSION_FRAME_US", 4000, 1);
        value.frame_floor_us = expert_server::tp1_cost("MAYA_DS4_EXPERT_SERVER_TP1_PP_FRAME_FLOOR_US", 8437, 1);
        value.overlap_ceiling_us = expert_server::tp1_cost("MAYA_DS4_EXPERT_SERVER_TP1_PP_OVERLAP_US", 54037, 1);
        return value;
    }();
    return policy;
}

// A single-GPU layer owns its copy frontier and has no rank rendezvous.
inline std::shared_ptr<Job> tp1_job(int first_cancellable) {
    auto job = std::make_shared<Job>();
    job->first_cancellable[0] = first_cancellable;
    return job;
}

template <typename Merge, typename Retry>
bool finish_tp1(const Work& work, const Reply& reply, Merge&& merge, Retry&& retry) {
    if (reply.ok) return merge(reply);
    for (const auto& expert : work.admission.accepted)
        if (!retry(expert.virtual_slot)) return false;
    return true;
}

}  // namespace maya::ds4::expert_server_prefill
