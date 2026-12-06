#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>

namespace maya::ds4::expert_server {

// Stock FP32 probe medians at 1, 2 and 4 compact rows. Beyond the
// measured range, extend by wire bytes at the measured large-frame rate.
inline int transport_us(int rows, int wire_bytes_per_row) {
    if (rows == 1) return 352;
    if (rows <= 4) return 432;
    return 432 + (rows - 4) * wire_bytes_per_row / 1200;
}

inline int finish_us(int rows, int picks, int experts, int wire_bytes_per_row) {
    if (!picks) return 0;
    // Use the distinct-slot linear fit and the repeat-slot marginal cost.
    return transport_us(rows, wire_bytes_per_row) + 175 + 90 * experts + 15 * (picks - experts);
}


// One routed decode pick: its expert server slot (-1 when the server does not hold the expert) and its row.
struct DecodePickCost {
    int slot;
    int row;
};

inline int profile_cpu_pick_us(int route_rows) {
    // Residual CPU time divided by residual picks in the R4 width profile.
    constexpr std::array costs{410, 390, 380, 375, 370};
    return costs[std::clamp(route_rows, 1, 5) - 1];
}

inline constexpr int exact_decode_max_rows = 5;

// The picks to send so the CPU lane and the expert server finish together, by the cost model above. Returns
// which picks go remote; none when the CPU lane alone is predicted to be fastest. Unless
// single_without_residual, a frame with one expert leaves some work local to overlap with.
template <std::size_t Capacity>
std::array<bool, Capacity> optimal_decode(std::span<const DecodePickCost> picks,
                                          int route_rows, bool single_without_residual,
                                          int wire_bytes_per_row) {
    assert(picks.size() <= Capacity && route_rows > 0 && route_rows <= exact_decode_max_rows);
    struct Group {
        int slot;
        std::array<int, exact_decode_max_rows> row_picks{};
    };
    std::array<Group, Capacity> groups;
    std::array<int, Capacity> pick_groups;
    int group_count = 0;
    unsigned present = 0;
    for (std::size_t i = 0; i < picks.size(); ++i) {
        pick_groups[i] = -1;
        const auto& pick = picks[i];
        if (pick.slot < 0) continue;
        assert(pick.row >= 0 && pick.row < route_rows);
        int group = 0;
        while (group < group_count && groups[group].slot != pick.slot) ++group;
        if (group == group_count) {
            groups[group] = Group{pick.slot};
            ++group_count;
        }
        ++groups[group].row_picks[pick.row];
        pick_groups[i] = group;
        present |= 1u << pick.row;
    }

    const int total = int(picks.size());
    const int cpu_pick_us = profile_cpu_pick_us(route_rows);
    unsigned best_mask = 0;
    int best_experts = 0, best_picks = 0, best_us = total * cpu_pick_us;
    using RankedGroup = std::pair<int, int>;
    std::array<RankedGroup, Capacity> ranked;
    auto rank_groups = [&](unsigned mask) {
        for (int group = 0; group < group_count; ++group) {
            int count = 0;
            for (unsigned rows = mask; rows; rows &= rows - 1)
                count += groups[group].row_picks[std::countr_zero(rows)];
            ranked[group] = {-count, group};
        }
        std::sort(ranked.begin(), ranked.begin() + group_count);
    };

    // The k largest group sizes can realize any pick count from k through
    // their sum. The two lane costs cross once, so test its adjacent integers.
    for (unsigned mask = present; mask; mask = (mask - 1) & present) {
        rank_groups(mask);
        const int rows = std::popcount(mask);
        int maximum = 0;
        for (int experts = 1; experts <= group_count && ranked[experts - 1].first < 0; ++experts) {
            maximum -= ranked[experts - 1].first;
            const int allowed = experts == 1 && !single_without_residual
                ? std::min(maximum, total - 1) : maximum;
            if (allowed < experts) continue;
            const int base = finish_us(rows, experts, experts, wire_bytes_per_row) - 15 * experts;
            const int crossing = (total * cpu_pick_us - base) / (cpu_pick_us + 15);
            for (int offset : {0, 1}) {
                const int assigned = std::clamp(crossing + offset, experts, allowed);
                const int cpu = (total - assigned) * cpu_pick_us;
                const int remote = finish_us(rows, assigned, experts, wire_bytes_per_row);
                const int time = std::max(cpu, remote);
                if (time < best_us || (time == best_us && best_mask && assigned > best_picks)) {
                    best_mask = mask;
                    best_experts = experts;
                    best_picks = assigned;
                    best_us = time;
                }
            }
        }
    }

    std::array<bool, Capacity> selected{};
    if (!best_mask) return selected;
    rank_groups(best_mask);
    std::array<bool, Capacity> active{}, represented{};
    for (int i = 0; i < best_experts; ++i) active[ranked[i].second] = true;
    int remaining = best_picks;
    for (std::size_t i = 0; i < picks.size(); ++i) {
        const int group = pick_groups[i];
        if (group < 0 || !active[group] || represented[group] || !(best_mask & (1u << picks[i].row))) continue;
        selected[i] = represented[group] = true;
        --remaining;
    }
    for (std::size_t i = 0; i < picks.size() && remaining > 0; ++i) {
        const int group = pick_groups[i];
        if (group < 0 || !active[group] || selected[i] || !(best_mask & (1u << picks[i].row))) continue;
        selected[i] = true;
        --remaining;
    }
    assert(remaining == 0);
    return selected;
}

}  // namespace maya::ds4::expert_server
