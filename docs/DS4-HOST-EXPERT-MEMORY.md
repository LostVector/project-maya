# DS4 host expert memory

On Linux, Maya can copy routed expert weights into a warm host arena and register them with HIP for GPU access. GPU DMA does not refresh the CPU page-table accessed bits that Linux reclaim uses. In the R9700 setup, the pin-first arena path uses `MAYA_DS4_ARENA_MLOCK=1` to keep the warm arena resident. Check the native engine's `VmLck` and `VmSwap` and record the actual arena bytes.

## Incremental startup loading

Set `MAYA_DS4_COPY_INCREMENTAL=1` for the Linux HIP packed MXFP4 warm cache. The loader registers spans before filling them. Each span covers at most 256 MiB. It advises DONTNEED only for whole source pages after their expert data is copied, and warms the remaining file-backed experts in bounded batches. The loader checks for at least 12 GiB of available host RAM after the next span, or the configured RAM margin if it is higher. The supported path uses one NUMA part, batched prefill, the static packed host cache and ordinary page-aligned registrations. HugeTLB, copy swapping, late pinning and zero-copy pulls select other loader paths.

For copied experts, use `MAYA_DS4_ARENA_MLOCK=1` with `MAYA_DS4_COPY_INCREMENTAL=1` and a memlock limit that covers the copied spans and registered buffers. The tested local recipe requires `vm.compact_unevictable_allowed=0` to keep background compaction from moving these locked pages. Check the loaded values with the doctor before starting a large model.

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

## Doctor checks

Use `./maya.sh --doctor` or `maya-ds4 --doctor` for a read-only Linux HIP check. Place `--doctor` first. The existing `./maya.sh --check` still checks GPU and setup prerequisites. The doctor uses the standard library through Python 3.10 or later. The Linux native executable embeds the same rules, so it can run from a prebuilt installation without a source checkout or a model.

```sh
./maya.sh --doctor --backend hip --config /path/to/config.json
./maya.sh --doctor --backend hip --pid 12345 --json
maya-ds4 --doctor --config /path/to/config.json
```

For a running engine, pass its native PID. The report uses the process's actual environment, memlock limit, locked bytes and swap. For a future launch, pass its config and run from the intended launch context so the inherited limit is representative. The projected lock and headroom checks use the decimal-GB warm cap and a 10 GB host-buffer allowance. Override the estimate with `--buffer-gb` when the workload has a measured buffer budget. A live projection credits the engine's existing locks so they are accounted for once. The local 212 GB warm-cap trial reached about 28 GiB MemAvailable, reduced the file cache, and regressed decode throughput in the reverse order. The doctor uses 30 GiB as an advisory threshold because a smaller file cache can increase refaults.

If the lock limit is too low, run `sudo prlimit --pid "$$" --memlock=unlimited:unlimited` in the intended launch shell before launching Maya. For a service, apply the limit in its own launch context. On Linux HIP startup, the native CLI prints compact warning and failure findings before loading the model. It skips network checks and still lets the loader handle the actual resource requirements.

PCIe speed and width are reported per AMD PCI function. The default report labels links `idle, unverified`. Run `--observe-pcie` while a normal short GPU workload is already active to sample its link under load. The doctor starts no GPU workload itself. Compare the endpoint's capability with the slot and upstream port wiring before treating a narrower loaded link as a fault.

For an expert server peer, scope a link-local address with `--expert-server-interface` if needed. ICMP reports reachability and average RTT. Supply `--expert-server-ssh HOST --expert-server-service UNIT` for a read-only query of the worker's listener and running executable fingerprint, and `--expert-server-sha256 HASH` to verify it against a known build. The same query reads each amdgpu power level on the server and warns unless it is `high` ([GPU clocks](DS4-EXPERT-SERVER.md#gpu-clocks)). The query uses an existing SSH host key. It leaves the worker's inference sockets alone.

The driver check reports the loaded `amdgpu` srcversion and presence and value of `kfd_userptr_pin`. The known v3 test module can expose the parameter while pinning is disabled. The disk check runs only when the repository has a `check_storage.py` helper. The standalone command exits with status 1 for a failed check and status 0 for warnings or informational findings.
