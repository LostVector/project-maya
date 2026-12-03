#pragma once

#if defined(MAYA_USE_HIP) && defined(MAYA_DS4_SPIN_DIAGNOSTICS)
#include <cstdint>
#include <hip/hip_runtime.h>

namespace maya::ds4::spin_diagnostics {

enum class Kind : unsigned {
    wait_seq, wait_flags, xfer_get, ar_sum, ar_rs, ar_rs16, ar2, helper_take,
    mx_wait, exl3_wait, markov_pick, pcie_fetch, count
};

inline constexpr const char* kernel_names[] = {
    "wait_seq_kernel", "wait_flags_kernel", "xfer_get_kernel", "ar_sum_kernel",
    "ar_rs_kernel", "ar_rs16_kernel", "ar2_kernel", "helper_take_kernel",
    "mx_wait_kernel", "win_wait_kernel", "markov_pick_kernel", "stream_fetch_kernel"
};
inline constexpr unsigned kinds = static_cast<unsigned>(Kind::count);
static_assert(sizeof(kernel_names) / sizeof(*kernel_names) == kinds);

struct alignas(64) Record {
    uint32_t ready;
    uint32_t resolved;
    uint32_t requested;
    uint32_t observed;
    uint32_t block;
    uint32_t thread;
    uint64_t address;
    uint64_t elapsed_ticks;
};

bool install_core(Record* records, uint64_t ticks);
bool install_gguf(Record* records, uint64_t ticks);
bool install_exl3(Record* records, uint64_t ticks);

#if defined(MAYA_DS4_SPIN_DEVICE_IMPL)
struct Config {
    Record* records;
    uint64_t ticks;
};

// Each translation unit owns the symbol and claims for its kernel kinds.
static __device__ Config device_config;
static __device__ unsigned claimed[kinds];

static bool install(Record* records, uint64_t ticks) {
    const Config config{records, ticks};
    return hipMemcpyToSymbol(HIP_SYMBOL(device_config), &config, sizeof(config)) == hipSuccess;
}

class Wait {
public:
    __device__ __forceinline__ explicit Wait(Kind kind) : kind_(static_cast<unsigned>(kind)) {
        if (device_config.records && !claimed[kind_]) start_ = wall_clock64();
    }

    __device__ __forceinline__ ~Wait() {
        if (!reported_) return;
        __threadfence_system();
        *reinterpret_cast<volatile uint32_t*>(&reported_->resolved) = 1;
    }

    __device__ __forceinline__ void poll(unsigned requested, const volatile unsigned* flag) {
        if (!start_ || (++iteration_ & 4095)) return;
        const uint64_t elapsed = wall_clock64() - start_;
        if (elapsed < device_config.ticks) return;
        start_ = 0;
        if (atomicCAS(claimed + kind_, 0u, 1u) != 0) return;
        reported_ = device_config.records + kind_;
        Record& record = *reported_;
        record.requested = requested;
        record.observed = *flag;
        record.block = blockIdx.x;
        record.thread = threadIdx.x;
        record.address = reinterpret_cast<uint64_t>(flag);
        record.elapsed_ticks = elapsed;
        __threadfence_system();
        *reinterpret_cast<volatile uint32_t*>(&record.ready) = 1;
    }

private:
    Record* reported_ = nullptr;
    uint64_t start_ = 0;
    unsigned iteration_ = 0;
    unsigned kind_;
};
#endif

} // namespace maya::ds4::spin_diagnostics
#endif

#if defined(MAYA_USE_HIP) && defined(MAYA_DS4_SPIN_DIAGNOSTICS) && defined(MAYA_DS4_SPIN_DEVICE_IMPL)
#define DS4_SPIN_START(name, kind) \
    ::maya::ds4::spin_diagnostics::Wait name(::maya::ds4::spin_diagnostics::Kind::kind)
#define DS4_SPIN_POLL(name, sequence, flag) (name).poll(sequence, flag)
#else
#define DS4_SPIN_START(name, kind) ((void) 0)
#define DS4_SPIN_POLL(name, sequence, flag) ((void) 0)
#endif
