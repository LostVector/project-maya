#pragma once

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>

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

}  // namespace maya::ds4::expert_server
