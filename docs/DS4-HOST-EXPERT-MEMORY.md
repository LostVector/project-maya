# DS4 host expert memory

On Linux, Maya can copy routed expert weights into a warm host arena and register them with HIP for GPU access. GPU DMA does not refresh the CPU page-table accessed bits that Linux reclaim uses. In the R9700 setup, the pin-first arena path uses `MAYA_DS4_ARENA_MLOCK=1` to keep the warm arena resident. Check the native engine's `VmLck` and `VmSwap` and record the actual arena bytes.

## KFD queue holds during compaction

KFD USERPTR registrations use MMU interval callbacks. If Linux invalidates a page in one of those ranges, KFD can stop the process's GPU queues while the driver refreshes its mappings. One host page can therefore pause both primary GPUs and the helper. Look for KFD SMI USERPTR eviction and restore on the engine's clock, then use the HSA invalidation callback to identify the intersecting address. Global `pgmigrate_success`, `compact_*` and kcompactd activity supply context. The exact callback range and its registered mapping establish attribution. [Linux KFD USERPTR implementation](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/amd/amdgpu/amdgpu_amdkfd_gpuvm.c)

With `vm.compact_unevictable_allowed=1`, Linux compaction can migrate resident mlocked pages. The December 4 R9700 trace captured KFD holds initiated by migration in the locked warm arena, as well as in locked ROCm host backing. In an arena-only run, the first two workload holds began in unlocked prefill staging. One lasted 11.13 seconds. The same compaction pass also invalidated pages in the locked arena. Those holds occurred during prefill. The earlier multi-second decode stalls did not recur in either instrumented workload.

On Linux HIP, `MAYA_DS4_ARENA_MLOCK=1` enables app-owned host buffer locking in this build. The validated all-buffer build preserved HIP's mapped addresses by mlocking the underlying ROCm host mapping before KFD registration and mlocking application-owned ranges before explicit HIP registration. Replacing mapped `hipHostMalloc` with anonymous `mmap` plus `hipHostRegister` failed the same-address check under the tested `HSA_USE_SVM=0` environment. The ROCm allocator and its matching free path remained part of the tested build.

## Local workstation setting

The validated local R9700 configuration uses `vm.compact_unevictable_allowed=0`, persisted in `/etc/sysctl.d/60-maya-no-unevictable-compaction.conf`. It makes compaction skip unevictable pages on this host. The workstation setting applies to all processes. Record the live value when comparing hold incidence or tail latency, alongside queue-stop addresses and the workload's actual compaction activity. [Linux kernel sysctl documentation](https://docs.kernel.org/admin-guide/sysctl/vm.html#compact-unevictable-allowed)

In the matched private replay with the setting at 0, the all-buffer-locked candidate recorded zero compaction-triggered HSA invalidations and zero queue holds during the eight decode fixtures, 32K anchor and exact resumed tail. The same binary at 1 recorded eight compaction-triggered startup holds and two prefill holds. Six short startup USERPTR holds remained at 0. Four had engine-thread HSA callers outside the instrumented migration path. Two had no matching callback. The host recorded about 2.10 million successful migrations and five compaction-daemon wakes during the retest.

Roll back the local setting by removing that file and running `sudo sysctl -w vm.compact_unevictable_allowed=1`. The December 4 trials kept `vm.compaction_proactiveness=20`.

The production R9700 cutover verified every live registration against the engine's locked VMAs. The 15-minute KFD capture after readiness recorded zero USERPTR holds, and native swap remained at zero. Text and vision smoke requests both received Evo replies.

The serving validation used the archived pin-first 200 GB arena build and ROCm 7.14. The all-buffer wrapper depends on the observed ROCm host-backing sequence. Recheck that sequence and mapped addresses after changing ROCm or the serving backend.
