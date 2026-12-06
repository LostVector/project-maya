#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>

namespace maya::ds4::expert_server_prefill {

struct EligibleExpert {
    int virtual_slot;
    int resident_slot;
    int rows;
};

struct Admission {
    std::vector<EligibleExpert> accepted;
    int row_bound = 0;
    std::uint64_t avoided_bytes_per_rank = 0;
};

struct Policy {
    int max_rows_per_expert = 16;
    int max_rows_per_layer = 256;
    int max_remote_job_us = 4000;
    int staging_us = 3500;
    double copy_bytes_per_us = 14340.;
    int frame_floor_us = 0;
    int overlap_ceiling_us = 0;
    // pack_balanced: after its proportional trim, grow back to the longest
    // admission prefix whose predicted finish still fits.
    bool fill = false;
};

inline Admission admit(std::span<const EligibleExpert> candidates,
                       int first_cancellable, int local_uploads,
                       std::uint64_t shard_bytes, const Policy& policy) {
    if (first_cancellable < 0 || local_uploads < 0 || !shard_bytes ||
        policy.max_rows_per_expert < 1 || policy.max_rows_per_layer < 1 ||
        policy.max_remote_job_us < 1 || policy.staging_us < 0 ||
        !(policy.copy_bytes_per_us > 0.))
        throw std::invalid_argument("invalid expert server prefill admission input");

    std::vector<EligibleExpert> ordered;
    for (const auto& expert : candidates) {
        if (expert.virtual_slot >= first_cancellable && expert.resident_slot >= 0 &&
            expert.rows > 0 && expert.rows <= policy.max_rows_per_expert)
            ordered.push_back(expert);
    }
    std::sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) {
        if (a.rows != b.rows) return a.rows < b.rows;
        return a.virtual_slot < b.virtual_slot;
    });

    Admission choice;
    for (const auto& expert : ordered) {
        const int remaining = local_uploads - static_cast<int>(choice.accepted.size()) - 1;
        const int row_bound = choice.row_bound + expert.rows;
        if (remaining <= 0 || row_bound > policy.max_rows_per_layer) break;
        const int frames = (row_bound + 15) / 16;
        const double estimated_remote_us =
            double(policy.staging_us) + double(frames) * policy.max_remote_job_us;
        const double retained_copy_us =
            double(remaining) * double(shard_bytes) / policy.copy_bytes_per_us;
        if (estimated_remote_us >= retained_copy_us) break;
        choice.accepted.push_back(expert);
        choice.row_bound = row_bound;
    }
    if (choice.accepted.size() < 2) return {};
    choice.avoided_bytes_per_rank = choice.accepted.size() * shard_bytes;
    return choice;
}

}  // namespace maya::ds4::expert_server_prefill
