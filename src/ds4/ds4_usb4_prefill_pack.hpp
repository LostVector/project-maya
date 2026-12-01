#pragma once

#include "ds4_usb4_prefill_transport.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <numeric>

namespace maya::ds4::evo_prefill {

inline bool pack(Work& out, const std::vector<int>& bounds, const int* vs,
                 int experts, const std::vector<int>& routes, const std::vector<float>& weights,
                 int input_rows, int pick_stride, int max_picks) {
    std::vector<int> resident(bounds.size()-1,-1);
    std::vector<int> observed(resident.size());
    for (const auto& selected : out.admission.accepted)
        resident[selected.virtual_slot] = selected.resident_slot;
    struct Active {
        int original;
        uint32_t first;
        std::vector<usb4::Worker::Pick> picks;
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

}  // namespace maya::ds4::evo_prefill
