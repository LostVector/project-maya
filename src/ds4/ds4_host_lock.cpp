// Linux HIP opt-in: lock DS4 host backing before KFD registration while preserving ROCm address aliases.
// KFD can quiesce every GPU queue in the process when the MMU invalidates a registered page. mlock
// keeps that memory resident. Whether compaction can migrate unevictable pages is a host policy.
#if defined(__linux__) && defined(MAYA_USE_HIP)

#include <hip/hip_runtime_api.h>

#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <time.h>
#include <dlfcn.h>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" {
hipError_t __real_hipHostMalloc(void**, size_t, unsigned);
hipError_t __real_hipHostRegister(void*, size_t, unsigned);
hipError_t __real_hipHostUnregister(void*);
hipError_t __real_hipHostFree(void*);
hipError_t __real_hipFreeHost(void*);
}

namespace {
bool enabled() {
    static const bool lock = [] {
        const char* value = std::getenv("MAYA_DS4_ARENA_MLOCK");
        if (!value) value = std::getenv("DS4_ARENA_MLOCK");
        return value && std::strcmp(value, "1") == 0;
    }();
    return lock;
}

void record(const char* op, void* address, size_t bytes, unsigned flags, hipError_t status, void* caller) {
    static const char* file = std::getenv("MAYA_DS4_HOST_LOCK_LOG");
    if (!file) return;
    auto* output = std::fopen(file, "a");
    if (!output) return;
    Dl_info info{};
    const auto relative = dladdr(caller, &info) ? reinterpret_cast<uintptr_t>(caller) -
                    reinterpret_cast<uintptr_t>(info.dli_fbase) : 0;
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const auto ns = (uint64_t) ts.tv_sec * 1000000000 + ts.tv_nsec;
    std::fprintf(output, "%s\t%" PRIxPTR "\t%zu\t%" PRIu64 "\t%x\t%d\t%" PRIxPTR "\n",
                 op, reinterpret_cast<uintptr_t>(address), bytes, ns, flags, (int) status, relative);
    std::fclose(output);
}

hipError_t lock_range(void* address, size_t bytes) {
    if (mlock(address, bytes) == 0) return hipSuccess;
    int error = errno;
    std::fprintf(stderr, "DS4_HOST_LOCK mlock failed for %zu bytes: %s\n", bytes, std::strerror(error));
    return hipErrorOutOfMemory;
}

}

extern "C" void* mmap(void* address, size_t length, int protection, int flags, int fd, off_t offset) noexcept {
    // Keep the regular mmap path allocation-free. Inspect only the HSA host-backing mapping shape.
    auto* mapped = reinterpret_cast<void*>(syscall(SYS_mmap, address, length, protection, flags, fd, offset));
    constexpr int runtime_flags = MAP_SHARED | MAP_FIXED | MAP_ANONYMOUS;
    if (mapped == MAP_FAILED || flags != runtime_flags || protection != (PROT_READ | PROT_WRITE) || fd != -1 ||
        offset != 0 || !enabled()) return mapped;
    void* caller = __builtin_return_address(0);
    Dl_info info{};
    if (!dladdr(caller, &info) || !std::strstr(info.dli_fname, "/libhsa-runtime64.so")) return mapped;
    // On this ROCm build KFD registers these backed ranges after the HSA runtime's mmap returns.
    // Keeping that runtime mapping preserves the same virtual address for CPU and GPU device kernels.
    // A separate mmap followed by hipHostRegister can return a different GPU alias under HSA_USE_SVM=0.
    const auto status = lock_range(mapped,length);
    record("locked-runtime-map", mapped, length, 0, status, caller);
    if (status == hipSuccess) return mapped;
    const int error = errno;
    munmap(mapped,length);
    errno = error;
    return MAP_FAILED;
}

extern "C" hipError_t __wrap_hipHostMalloc(void** result, size_t bytes, unsigned flags) {
    auto status = __real_hipHostMalloc(result, bytes, flags);
    if (enabled() && result && status == hipSuccess && *result)
        record("locked-allocation", *result, bytes, flags, status, __builtin_return_address(0));
    return status;
}

extern "C" hipError_t __wrap_hipHostRegister(void* address, size_t bytes, unsigned flags) {
    if (!enabled() || !address || !bytes) return __real_hipHostRegister(address, bytes, flags);
    auto status = lock_range(address, bytes);
    if (status == hipSuccess) status = __real_hipHostRegister(address, bytes, flags);
    // Application registrations in this engine own their mappings. The original owner releases the
    // mlock with munmap, including for arena spans that already had a lock before this wrapper.
    record("locked-registration", address, bytes, flags, status, __builtin_return_address(0));
    return status;
}

extern "C" hipError_t __wrap_hipHostFree(void* address) {
    auto status = __real_hipHostFree(address);
    if (enabled()) record("free-locked-allocation", address, 0, 0, status, __builtin_return_address(0));
    return status;
}

extern "C" hipError_t __wrap_hipFreeHost(void* address) {
    auto status = __real_hipFreeHost(address);
    if (enabled()) record("free-locked-allocation", address, 0, 0, status, __builtin_return_address(0));
    return status;
}

extern "C" hipError_t __wrap_hipHostUnregister(void* address) {
    auto status = __real_hipHostUnregister(address);
    if (enabled()) record("unregister", address, 0, 0, status, __builtin_return_address(0));
    return status;
}

#endif
