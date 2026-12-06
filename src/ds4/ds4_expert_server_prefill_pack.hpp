#pragma once

#include "ds4_expert_server_finish_time.hpp"
#include "ds4_expert_server_prefill_transport.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <numeric>

namespace maya::ds4::expert_server_prefill {

inline bool pack(Work& out, const std::vector<int>& bounds, const int* vs,
                 int experts, std::span<const int> routes, std::span<const float> weights,
                 int input_rows, int pick_stride, int max_picks) {
    std::vector<int> resident(bounds.size()-1,-1);
    std::vector<int> observed(resident.size());
    for (const auto& selected : out.admission.accepted)
        resident[selected.virtual_slot] = selected.resident_slot;
    struct Active {
        int original;
        uint32_t first;
        std::vector<expert_server::Worker::Pick> picks;
    };
    std::vector<Active> active;
    for (int r=0; r<input_rows; ++r) {
        Active row{r, UINT32_MAX, {}};
        for (int i=0; i<max_picks; ++i) {
            const size_t at=size_t(r)*pick_stride+i;
            const int expert=routes[at];
            if (expert<0 || expert>=experts || vs[expert]<0 || size_t(vs[expert])>=resident.size())
                return false;
            const int slot=resident[vs[expert]];
            if (slot<0) continue;
            ++observed[vs[expert]];
            row.first=std::min(row.first,static_cast<uint32_t>(slot));
            row.picks.push_back({uint32_t(slot),0u,uint32_t(i),weights[at]});
        }
        if (!row.picks.empty()) active.push_back(std::move(row));
    }
    for (const auto& selected : out.admission.accepted)
        if (observed[selected.virtual_slot]!=selected.rows) return false;
    if (active.empty() || active.size()>size_t(out.admission.row_bound) || active.size()>layer_row_limit)
        return false;
    std::stable_sort(active.begin(), active.end(),
                     [](const Active& a, const Active& b) { return a.first<b.first; });
    out.rows.count=int(active.size());
    out.skip.resize(resident.size());
    for (const auto& selected : out.admission.accepted) out.skip[selected.virtual_slot]=true;
    for (int r=0; r<out.rows.count; ++r) {
        if (r%frame_rows==0) out.frames.emplace_back();
        auto& frame=out.frames.back();
        out.rows.original[r]=active[r].original;
        frame.input_rows.push_back(r);
        for (auto pick : active[r].picks) {
            pick.row=uint32_t(r%frame_rows);
            frame.picks.push_back(pick);
        }
    }
    return true;
}

// Per-layer guard calibrated from the two stock short-tail repeats. Use
// the 90th-percentile service cost and 20th-percentile overlap window as
// limits on the shared frame model and the remaining copy budget.
struct FinishTime {
    int expert_server_us = 0;
    int gpu_us = 0;
};

inline FinishTime predict_finish(const Work& work, int input_rows, int local_uploads,
                                 std::uint64_t shard_bytes, const Policy& policy) {
    const int tail = std::clamp(input_rows, 512, 1024) - 512;
    const int frame_floor_us = policy.frame_floor_us ? policy.frame_floor_us : 8437 - 1391 * tail / 512;
    const int overlap_ceiling_us = policy.overlap_ceiling_us ? policy.overlap_ceiling_us : 54037 + 18051 * tail / 512;
    const int retained = local_uploads - int(work.admission.accepted.size());
    FinishTime time{policy.staging_us, std::min(overlap_ceiling_us,
        int(retained * double(shard_bytes) / policy.copy_bytes_per_us))};
    for (const auto& frame : work.frames) {
        const int rows = int(frame.input_rows.size());
        std::array<uint32_t, frame_rows * expert_server::picks_per_row> slots;
        auto end = std::transform(frame.picks.begin(), frame.picks.end(), slots.begin(),
                                  [](const auto& pick) { return pick.slot; });
        std::sort(slots.begin(), end);
        const int experts = int(std::unique(slots.begin(), end) - slots.begin());
        const int modeled_us = expert_server::finish_us(rows, int(frame.picks.size()), experts,
                                                dimension * 2 * sizeof(float));
        // Keep a fixed part for each RPC even when its final frame is short.
        time.expert_server_us += std::max(modeled_us, frame_floor_us * (rows + 4) / (frame_rows + 4));
    }
    return time;
}

inline bool pack_balanced(Work& out, const std::vector<int>& bounds, const int* vs,
                          int experts, std::span<const int> routes, std::span<const float> weights,
                          int rows, int pick_stride, int max_picks, int local_uploads,
                          std::uint64_t shard_bytes, const Policy& policy, FinishTime& time) {
    const auto admitted = std::move(out.admission);
    // Pack the first `count` admitted experts. -1: the routes disagree; 1: it fits; 0: it does not.
    const auto attempt = [&](std::size_t count, Work& work, FinishTime& finish) {
        work = {};
        work.admission.accepted.assign(admitted.accepted.begin(), admitted.accepted.begin() + count);
        for (const auto& expert : work.admission.accepted) work.admission.row_bound += expert.rows;
        work.admission.avoided_bytes_per_rank = count * shard_bytes;
        if (!pack(work, bounds, vs, experts, routes, weights, rows, pick_stride, max_picks)) return -1;
        finish = predict_finish(work, rows, local_uploads, shard_bytes, policy);
        return finish.expert_server_us <= finish.gpu_us ? 1 : 0;
    };
    // The admission order is stable. Drop a proportional suffix until the
    // packed frames fit, verifying each candidate before publishing its skip mask.
    std::size_t count = admitted.accepted.size(), fits = 0, misses = count + 1;
    Work best;
    FinishTime best_time;
    while (count >= 2) {
        Work work;
        FinishTime finish;
        const int result = attempt(count, work, finish);
        if (result < 0) return false;
        time = finish;
        if (result) {
            fits = count;
            best = std::move(work);
            best_time = finish;
            break;
        }
        misses = count;
        count = std::min(count - 1, count * std::size_t(std::max(0, finish.gpu_us)) / std::size_t(finish.expert_server_us));
    }
    if (!fits) {
        out = {};
        return true;
    }
    // The proportional step can overshoot: search the dropped part for the
    // longest prefix that still fits.
    while (policy.fill && misses - fits > 1) {
        const std::size_t middle = fits + (misses - fits) / 2;
        Work work;
        FinishTime finish;
        const int result = attempt(middle, work, finish);
        if (result < 0) return false;
        if (result) {
            fits = middle;
            best = std::move(work);
            best_time = finish;
        } else {
            misses = middle;
        }
    }
    out = std::move(best);
    time = best_time;
    return true;
}

#if defined(__HIPCC__) || defined(__CUDACC__)
__global__ static void gather_rows(const float* source, float* compact, RowList rows) {
    const int col=blockIdx.x*blockDim.x+threadIdx.x;
    const int row=blockIdx.y;
    if (col<dimension)
        compact[size_t(row)*dimension+col]=source[size_t(rows.original[row])*dimension+col];
}
__global__ static void add_rows(float* dest, const float* compact, RowList rows) {
    const int col=blockIdx.x*blockDim.x+threadIdx.x;
    const int row=blockIdx.y;
    if (col<dimension)
        dest[size_t(rows.original[row])*dimension+col]+=compact[size_t(row)*dimension+col];
}
#endif

}  // namespace maya::ds4::expert_server_prefill
