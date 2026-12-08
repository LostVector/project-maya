#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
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

// MAYA_DS4_EXPERT_SERVER_DECODE_BALANCE=4: the exact split on costs fitted to measured lane calls
// (DS4_LANE_CALL_LOG). The CPU lane's cost is per distinct expert, since an expert's weights are read once
// for all its rows. The expert server's is a per-row transport, plus a cost per distinct expert and per extra
// pick of an expert. An expert is sent whole or not at all within the frame's rows; one split between the
// two sides would be read on both. MAYA_DS4_EXPERT_SERVER_SPLIT_COSTS overrides the costs:
// "cpu_base,cpu_expert,cpu_extra_pick,t1,t2,t3,t4,t5,remote_expert,remote_extra_pick" (microseconds).
struct FittedSplitCosts {
    // (fitted 2026-12-08 to 440,672 lane calls on the three-R9700 lead and the Strix Halo expert server, medians:
    //  the CPU lane 395 us an expert; the server 460 + 43 a row beyond the first + 98 an expert + 10 an extra pick)
    int cpu_base_us = 0, cpu_expert_us = 395, cpu_extra_pick_us = 10;
    std::array<int, exact_decode_max_rows> transport_us{460, 503, 546, 589, 632};
    int remote_expert_us = 98, remote_extra_pick_us = 10;

    static FittedSplitCosts parse(const char* text) {
        FittedSplitCosts c;
        if (!text || !*text) return c;
        int v[10];
        int n = 0;
        const char* p = text;
        while (n < 10 && *p) {
            char* end = nullptr;
            const long x = std::strtol(p, &end, 10);
            if (end == p || x < 0 || x > 100000) return FittedSplitCosts{};
            v[n++] = int(x);
            p = *end == ',' ? end + 1 : end;
            if (*end != ',' && *end) return FittedSplitCosts{};
        }
        if (n != 10) return FittedSplitCosts{};
        c.cpu_base_us = v[0], c.cpu_expert_us = v[1], c.cpu_extra_pick_us = v[2];
        for (int i = 0; i < exact_decode_max_rows; ++i) c.transport_us[size_t(i)] = v[3 + i];
        c.remote_expert_us = v[8], c.remote_extra_pick_us = v[9];
        return c;
    }
    int cpu_us(int experts, int picks) const {
        return picks ? cpu_base_us + cpu_expert_us * experts + cpu_extra_pick_us * (picks - experts) : 0;
    }
    int remote_us(int rows, int experts, int picks) const {
        if (!picks) return 0;
        const int r = std::clamp(rows, 1, exact_decode_max_rows);
        return transport_us[size_t(r - 1)] + remote_expert_us * experts + remote_extra_pick_us * (picks - experts);
    }
};

// One routed decode pick for the fitted split: its expert, expert server slot (-1: not held) and row.
struct FittedPick {
    int expert;
    int slot;
    int row;
};

// The picks to send (true) so the two sides finish together by FittedSplitCosts; none when the CPU lane alone
// is predicted fastest.
template <std::size_t Capacity>
std::array<bool, Capacity> fitted_decode(std::span<const FittedPick> picks, int route_rows,
                                         const FittedSplitCosts& costs) {
    assert(picks.size() <= Capacity && route_rows > 0 && route_rows <= exact_decode_max_rows);
    struct Group {
        int expert = -1;
        bool held = false;
        std::array<int, exact_decode_max_rows> row_picks{};
    };
    std::array<Group, Capacity> groups;
    std::array<int, Capacity> pick_group{};
    int group_count = 0;
    unsigned held_rows = 0;
    for (std::size_t i = 0; i < picks.size(); ++i) {
        int g = 0;
        while (g < group_count && groups[size_t(g)].expert != picks[i].expert) ++g;
        if (g == group_count) groups[size_t(group_count++)] = Group{picks[i].expert, picks[i].slot >= 0, {}};
        ++groups[size_t(g)].row_picks[size_t(picks[i].row)];
        pick_group[i] = g;
        if (picks[i].slot >= 0) held_rows |= 1u << picks[i].row;
    }
    const int total = int(picks.size());
    int best_us = costs.cpu_us(group_count, total);
    unsigned best_mask = 0;
    std::array<bool, Capacity> best_sent{};   // (by group)
    std::array<int, Capacity> order{};
    for (unsigned mask = held_rows; mask; mask = (mask - 1) & held_rows) {
        // the held groups with picks in the mask's rows: those wholly inside it first, then by picks in it
        std::array<int, Capacity> in{}, out{};
        int candidates = 0;
        for (int g = 0; g < group_count; ++g) {
            for (int r = 0; r < route_rows; ++r)
                (mask & (1u << r) ? in : out)[size_t(g)] += groups[size_t(g)].row_picks[size_t(r)];
            if (groups[size_t(g)].held && in[size_t(g)] > 0) order[size_t(candidates++)] = g;
        }
        std::sort(order.begin(), order.begin() + candidates, [&](int a, int b) {
            if ((out[size_t(a)] == 0) != (out[size_t(b)] == 0)) return out[size_t(a)] == 0;
            return in[size_t(a)] > in[size_t(b)];
        });
        int local_experts = group_count, local_picks = total, sent_experts = 0, sent_picks = 0;
        unsigned rows = 0;
        for (int k = 0; k < candidates; ++k) {
            const int g = order[size_t(k)];
            ++sent_experts;
            sent_picks += in[size_t(g)];
            local_picks -= in[size_t(g)];
            if (out[size_t(g)] == 0) --local_experts;
            for (int r = 0; r < route_rows; ++r)
                if ((mask & (1u << r)) && groups[size_t(g)].row_picks[size_t(r)]) rows |= 1u << r;
            const int time = std::max(costs.cpu_us(local_experts, local_picks),
                                      costs.remote_us(std::popcount(rows), sent_experts, sent_picks));
            if (time < best_us) {
                best_us = time;
                best_mask = mask;
                best_sent = {};
                for (int j = 0; j <= k; ++j) best_sent[size_t(order[size_t(j)])] = true;
            }
        }
    }
    std::array<bool, Capacity> selected{};
    if (!best_mask) return selected;
    for (std::size_t i = 0; i < picks.size(); ++i)
        selected[i] = best_sent[size_t(pick_group[i])] && (best_mask & (1u << picks[i].row));
    return selected;
}

}  // namespace maya::ds4::expert_server
