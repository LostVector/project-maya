#!/usr/bin/env python3
"""Read-only DS4 host diagnostics. This module is also embedded in maya-ds4."""

import argparse
from collections.abc import Callable
from dataclasses import asdict, dataclass
import json
import math
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import time

GIB = 1 << 30
GB = 10**9
DOC = "https://github.com/LostVector/project-maya/blob/LostVector/ds4-doctor-20261204/docs/DS4-HOST-EXPERT-MEMORY.md"
DRIVER_V3 = "0C96642B208C4DE86071EDB"


@dataclass(frozen=True)
class Finding:
    check: str
    status: str
    finding: str
    why: str
    doc: str
    fix: str


@dataclass
class Host:
    root: Path = Path("/")
    run: Callable = subprocess.run
    sleep: Callable = time.sleep

    def path(self, name):
        return self.root / name.lstrip("/")

    def read(self, name):
        try:
            return self.path(name).read_text().strip()
        except (OSError, UnicodeError):
            return None

    def command(self, args, timeout=3):
        try:
            return self.run(args, capture_output=True, text=True, timeout=timeout, check=False)
        except (OSError, subprocess.TimeoutExpired):
            return None


def note(check, finding, why, fix="", status="ok", anchor="doctor-checks"):
    return Finding(check, status, finding, why, f"{DOC}#{anchor}", fix)


def assignment(env, key):
    return env.get("MAYA_" + key, env.get(key))


def expert_server_assignment(env, key):
    """DS4_EXPERT_SERVER_<key>, or its name before the rename (DS4_USB4_ for the decode link, else DS4_EVO_)."""
    value = assignment(env, "DS4_EXPERT_SERVER_" + key)
    return value if value is not None else assignment(env, ("DS4_USB4_" if key in ("PEER", "PORT") else "DS4_EVO_") + key)


def numeric(value, default=None):
    try:
        parsed = float(value)
        return parsed if math.isfinite(parsed) and parsed >= 0 else default
    except (TypeError, ValueError):
        return default


def mem_field(data, name):
    match = re.search(rf"^{re.escape(name)}:\s+(\d+) kB$", data or "", re.M)
    return int(match[1]) * 1024 if match else None


def lock_limit(data):
    match = re.search(r"^Max locked memory\s+(unlimited|\d+)\s+(unlimited|\d+)\s+bytes", data or "", re.M)
    return tuple(math.inf if value == "unlimited" else int(value) for value in match.groups()) if match else None


def gib(amount):
    return f"{amount / GIB:.1f} GiB"


def memory_checks(host, env, options):
    proc = f"/proc/{options.pid or 'self'}"
    cap = numeric(assignment(env, "DS4_WARM_CAP_GB"))
    buffers = options.buffer_gb * GB
    warm = cap * GB if cap is not None and options.mmap_experts != "on" else 0
    mlock = assignment(env, "DS4_ARENA_MLOCK") == "1"
    status = host.read(f"{proc}/status")
    locked = mem_field(status, "VmLck") if options.pid else None
    if mlock:
        planned = max(warm + buffers, locked or 0)
        reason = "HIP host buffers and copied expert weights must fit the engine's soft locked-memory limit."
        fix = 'sudo prlimit --pid "$$" --memlock=unlimited:unlimited'
        limit = lock_limit(host.read(f"{proc}/limits"))
        basis = f"estimated {gib(planned)} ({gib(warm)} capped warm copies + {gib(buffers)} buffer budget)"
        if limit is None:
            yield note("memlock", f"Cannot read {proc}/limits for {basis}", reason,
                       f"cat {proc}/limits", "warn")
        elif limit[0] < planned:
            soft = f"{limit[0] / (1 << 20):.1f} MiB" if limit[0] < GIB else gib(limit[0])
            yield note("memlock", f"RLIMIT_MEMLOCK soft {soft} is below {basis}",
                       reason, fix, "fail")
        else:
            soft = "unlimited" if math.isinf(limit[0]) else gib(limit[0])
            verified = f", VmLck {gib(locked)}" if locked is not None else ""
            yield note("memlock", f"RLIMIT_MEMLOCK soft {soft} covers {basis}{verified}", reason)
        if cap is None:
            yield note("warm-cap", "Copied-expert cap is automatic or unknown",
                       "The estimate covers buffers. An explicit cap also lets the doctor budget the warm arena.",
                       "export MAYA_DS4_WARM_CAP_GB=200")
        allowed = host.read("/proc/sys/vm/compact_unevictable_allowed")
        reason = "Compaction of mlocked pages can invalidate AMD KFD USERPTR and hold every GPU queue until restore."
        if allowed == "1":
            yield note("compaction", "vm.compact_unevictable_allowed=1 permits compaction of mlocked buffers",
                       reason, "sudo sysctl -w vm.compact_unevictable_allowed=0", "warn",
                       "kfd-queue-holds-during-compaction")
        elif allowed == "0":
            yield note("compaction", "vm.compact_unevictable_allowed=0", reason,
                       anchor="kfd-queue-holds-during-compaction")
        else:
            yield note("compaction", "Cannot verify compaction of unevictable pages", reason,
                       "sysctl vm.compact_unevictable_allowed", "warn")
    elif warm >= 64 * GB:
        yield note("memlock", f"Warm copied-expert cap {gib(warm)} with arena locking off",
                   "GPU DMA does not refresh CPU accessed bits. MGLRU can mark GPU-read expert pages as cold and swap them.",
                   'sudo prlimit --pid "$$" --memlock=unlimited:unlimited\nexport MAYA_DS4_ARENA_MLOCK=1',
                   "warn")

    meminfo = host.read("/proc/meminfo")
    swap = mem_field(meminfo, "SwapTotal")
    swappiness = host.read("/proc/sys/vm/swappiness")
    used = mem_field(status, "VmSwap") if options.pid else None
    running = f", engine VmSwap {gib(used)}" if used is not None else ""
    summary = gib(swap) if swap is not None else "unknown"
    yield note("swap", f"Swap total {summary}, vm.swappiness={swappiness or 'unknown'}{running}",
               "System swap can coexist with locked engine ranges. VmSwap identifies sampled engine swap.")

    if warm > 0:
        available = mem_field(meminfo, "MemAvailable")
        if available is None:
            yield note("headroom", "Cannot project headroom without MemAvailable",
                       "Large expert arenas compete with file-cache pages used by decode.",
                       "grep '^MemAvailable:' /proc/meminfo", "warn")
        else:
            booked = max(0, warm + buffers - (locked or 0))
            remaining = available - booked
            adjusted = " after crediting the running engine's VmLck" if locked else ""
            safe = max(0, math.floor((available + (locked or 0) - 30 * GIB - buffers) / GB))
            yield note("headroom", f"Projected MemAvailable {gib(remaining)}{adjusted}",
                       "Below about 30 GiB, file-cache refaults can hurt decode. The local 212 GB warm-cap run regressed.",
                       f"export MAYA_DS4_WARM_CAP_GB={safe}" if remaining < 30 * GIB else "",
                       "warn" if remaining < 30 * GIB else "ok")

    svm = env.get("HSA_USE_SVM")
    wants_ro = options.read_only_files or assignment(env, "DS4_FILE_PREFILL_IN_PLACE") == "1"
    reason = ("HSA_USE_SVM=0 was used in the locked-arena serving profile. On this ROCm path, read-only file "
              "registration can fail with SVM disabled. Keep the copied arena when using that profile.")
    if wants_ro and svm == "0":
        yield note("hsa-svm", "Read-only file registration requested with HSA_USE_SVM=0", reason,
                   "export HSA_USE_SVM=1", "warn")
    else:
        yield note("hsa-svm", f"HSA_USE_SVM={svm if svm is not None else 'unset (ROCm default)'}", reason)

    modes = {key: host.read(f"/sys/kernel/mm/transparent_hugepage/{key}") for key in ("enabled", "defrag")}
    modes = {key: next(iter(re.findall(r"\[([^\]]+)\]", data or "")), data or "unavailable")
             for key, data in modes.items()}
    yield note("thp", f"THP enabled={modes['enabled']}, defrag={modes['defrag']}",
               "THP allocation and defrag can influence compaction and startup behavior.")


def driver_check(host):
    module = "/sys/module/amdgpu"
    version = host.read(f"{module}/srcversion")
    pin = host.read(f"{module}/parameters/kfd_userptr_pin")
    if version == DRIVER_V3:
        build = "known v3 test patch"
    elif pin is not None:
        build = "module exposes the pin patch parameter"
    else:
        build = "stock-like interface (pin parameter absent); exact build unverified"
    return note("amdgpu", f"amdgpu srcversion={version or 'unavailable'}, {build}, "
                f"kfd_userptr_pin={pin if pin is not None else 'absent'}",
                "The test module can expose KFD long-term pinning. Its presence alone does not mean it is enabled.")


def pcie_checks(host, options):
    dirs = sorted(host.path("/sys/bus/pci/devices").glob("*"))
    gpus = [entry for entry in dirs if host.read(f"/sys/bus/pci/devices/{entry.name}/vendor") == "0x1002"
            and (host.read(f"/sys/bus/pci/devices/{entry.name}/class") or "").startswith(("0x03", "0x12"))]
    usage = {entry.name: [] for entry in gpus}
    for sample in range(3 if options.observe_pcie else 0):
        if sample:
            host.sleep(.2)
        for entry in gpus:
            usage[entry.name].append(numeric(host.read(f"/sys/bus/pci/devices/{entry.name}/gpu_busy_percent"), 0))
    for entry in gpus:
        prefix = f"/sys/bus/pci/devices/{entry.name}"
        current_speed = host.read(f"{prefix}/current_link_speed") or "unknown"
        cap_speed = host.read(f"{prefix}/max_link_speed") or "unknown"
        current_width, cap_width = (host.read(f"{prefix}/{kind}_link_width") or "unknown"
                                    for kind in ("current", "max"))
        settled = usage[entry.name] and all(busy >= 20 for busy in usage[entry.name])
        observed = "under observed load" if settled else "idle, unverified"
        cur = (numeric(current_speed.split()[0]), numeric(current_width))
        cap = (numeric(cap_speed.split()[0]), numeric(cap_width))
        below = settled and all(value is not None for value in (*cur,*cap)) and any(a < b for a,b in zip(cur,cap))
        fix = ("sudo lspci -vv -s " + entry.name if below else
               "python3 tools/ds4/doctor.py --backend hip --observe-pcie" if not settled else "")
        yield note("pcie", f"{entry.name}: {observed}, {current_speed} x{current_width}, "
                   f"device cap {cap_speed} x{cap_width}",
                   "Idle links can downtrain. Under load, compare with the port and slot wiring as well as the device cap.",
                   fix, "warn" if below else "ok")


def storage_check(host, options):
    if options.repository is None:
        return
    for relative in ("tools/ds4/check_storage.py", "tools/check_storage.py", "check_storage.py"):
        helper = options.repository / relative
        if helper.is_file():
            cmd = [sys.executable, str(helper), "--expected-extra-gib", str(options.expected_extra_gib)]
            result = host.command(cmd, timeout=5)
            passed = result is not None and result.returncode == 0
            detail = (result.stdout.strip() or result.stderr.strip()).splitlines() if result else []
            yield note("disk", f"Repository disk reserve {'passed' if passed else 'unverified or insufficient'}"
                       + (f": {detail[-1]}" if detail else ""),
                       "Bulk expert work needs enough local disk for the configured reserve and expected writes.",
                       shlex.join(cmd) if not passed else "", "ok" if passed else "fail")
            return


def expert_server_checks(host, env, options):
    endpoints = [(peer, int(port)) for peer, port in (
        (expert_server_assignment(env, "PEER"), numeric(expert_server_assignment(env, "PORT"), 45782)),
        (expert_server_assignment(env, "PP_PEER"), numeric(expert_server_assignment(env, "PP_PORT"), 45821)))
                 if peer and not peer.startswith("-") and 0 < port <= 65535]
    if not endpoints or options.startup:
        return
    # the lead scopes link-local peers to MAYA_DS4_EXPERT_SERVER_INTERFACE, thunderbolt0 by default
    link = options.expert_server_interface or expert_server_assignment(env, "INTERFACE") or "thunderbolt0"
    targets = {peer if "%" in peer or not peer.lower().startswith("fe80:") else f"{peer}%{link}"
               for peer, _ in endpoints}
    for peer in sorted(targets):
        cmd = ["ping", "-n", "-c", "3", "-W", "0.5", "--", peer]
        result = host.command(cmd, timeout=4)
        stats = re.search(r"= [\d.]+/([\d.]+)/[\d.]+/[\d.]+ ms", result.stdout) if result else None
        reachable = result is not None and result.returncode == 0
        yield note("expert-server-rtt", f"Expert server {peer}: " + (f"reachable, average RTT {stats[1]} ms" if stats else
                   "reachable, RTT unparsed" if reachable else "ICMP reachability unverified"),
                   "A scoped link-local ping measures the transport without opening the worker's model sockets.",
                   shlex.join(cmd) if not reachable else "", "ok" if reachable else "warn")

    if not options.expert_server_ssh or not options.expert_server_service:
        yield note("expert-server", "Expert server listener and executable fingerprint unverified",
                   "ICMP checks the peer rather than the worker. Supply an SSH target and user service to check both.",
                   "python3 tools/ds4/doctor.py --expert-server-ssh <ssh-host> --expert-server-service <unit>")
        return

    service = shlex.quote(options.expert_server_service)
    remote = (f"set -eu; systemctl --user is-active --quiet {service}; "
              f"pid=$(systemctl --user show {service} -p MainPID --value); "
              'test "$pid" -gt 0; sha256sum "/proc/$pid/exe"; ss -H -lnt; '
              'for f in /sys/bus/pci/drivers/amdgpu/*/power_dpm_force_performance_level; do '
              'if [ -r "$f" ]; then echo "amdgpu-dpm ${f%/*} $(cat "$f")"; fi; done')
    cmd = ["ssh", "-o", "BatchMode=yes", "-o", "StrictHostKeyChecking=yes", "-o", "UpdateHostKeys=no",
           "-o", "ControlPath=none", "-o", "ConnectTimeout=3", "--", options.expert_server_ssh, remote]
    probe = host.command(cmd, timeout=8)
    output = probe.stdout if probe and probe.returncode == 0 else ""
    fp = re.match(r"^([0-9a-f]{64})\s", output)
    listener_ports = {int(line.split()[3].rsplit(":",1)[1]) for line in output.splitlines()[1:]
                      if len(line.split()) > 3 and line.split()[3].rsplit(":",1)[-1].isdigit()}
    missing = {port for _, port in endpoints} - listener_ports
    matches = fp and (not options.expert_server_sha256 or fp[1] == options.expert_server_sha256.lower())
    state = ("fingerprint unavailable" if not fp else f"SHA-256 {fp[1]}")
    if fp and not matches:
        state += ", differs from expected"
    if missing:
        state += f", unverified listener ports {', '.join(map(str, sorted(missing)))}"
    yield note("expert-server", f"{options.expert_server_service}: {state}",
               "Compare the running executable and the configured ports with the validated worker.",
               shlex.join(cmd) if not matches or missing else "", "ok" if matches and not missing else "warn")
    if not output:
        return
    levels = [line.split()[1:3] for line in output.splitlines()
              if line.startswith("amdgpu-dpm ") and len(line.split()) == 3]
    slow = [(path, level) for path, level in levels if level != "high"]
    why = ("Under auto the server's GPU drops to its idle clock between decode frames; frames after a few "
           "milliseconds of idle took about 2.3x as long, and pinning it to high made decode 4-5% faster.")
    if not levels:
        yield note("expert-server-gpu-power", "Expert server GPU power level unverified", why, status="warn")
    elif slow:
        fix = "; ".join(f"echo high | sudo tee {path}/power_dpm_force_performance_level" for path, _ in slow)
        yield note("expert-server-gpu-power", "Expert server GPU power level " +
                   ", ".join(f"{path.rsplit('/', 1)[-1]}={level}" for path, level in slow), why,
                   f"ssh {shlex.quote(options.expert_server_ssh)} {shlex.quote(fix)}", "warn")
    else:
        yield note("expert-server-gpu-power", "Expert server GPU power level high", why)


def inspect(host, env, options, platform=sys.platform):
    if not platform.startswith("linux") or options.backend != "hip":
        return [note("platform", "Host-memory and KFD checks apply to Linux HIP",
                     "CUDA, Metal and Windows do not use these Linux AMD KFD settings.")]
    checks = list(memory_checks(host, env, options))
    if not options.startup:
        checks.append(driver_check(host))
        checks.extend(pcie_checks(host, options))
        checks.extend(storage_check(host, options))
        checks.extend(expert_server_checks(host, env, options))
    return checks


def option_from_args(args, name):
    for index, word in enumerate(args[:-1]):
        if word == name:
            return args[index+1]
    return None


def root_directory():
    file = globals().get("__file__")
    return Path(file).resolve().parents[2] if file else None


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--backend", choices=("hip","cuda","metal"))
    parser.add_argument("--config", type=Path, help="read a DS4 serving JSON config without launching it")
    parser.add_argument("--pid", type=int, help="inspect a live DS4 engine's environment, limits and VmLck")
    parser.add_argument("--mmap-experts", choices=("auto","on","off"))
    parser.add_argument("--buffer-gb", type=float, default=10, help="planned pinned-buffer allowance in decimal GB")
    parser.add_argument("--read-only-files", action="store_true", help="check the read-only file registration path")
    parser.add_argument("--observe-pcie", action="store_true", help="sample existing GPU load and PCIe state")
    parser.add_argument("--repository", type=Path, default=root_directory(), help=argparse.SUPPRESS)
    parser.add_argument("--expected-extra-gib", type=float, default=1)
    parser.add_argument("--expert-server-interface", "--evo-interface", help="scope for unscoped link-local expert server addresses (default: the config's "
                        "MAYA_DS4_EXPERT_SERVER_INTERFACE, else thunderbolt0)")
    parser.add_argument("--expert-server-ssh", "--evo-ssh", help="known SSH destination for a read-only worker query")
    parser.add_argument("--expert-server-service", "--evo-service", help="remote systemd user service for the expert server")
    parser.add_argument("--expert-server-sha256", "--evo-sha256", help="expected running expert server executable SHA-256")
    parser.add_argument("--json", action="store_true", help="return structured findings")
    parser.add_argument("--startup", action="store_true", help=argparse.SUPPRESS)
    opts = parser.parse_args(argv)
    if numeric(opts.buffer_gb) is None or numeric(opts.expected_extra_gib) is None:
        parser.error("buffer and disk allowances must be finite and non-negative")
    if opts.pid is not None and opts.pid < 1:
        parser.error("--pid must be positive")
    if opts.expert_server_ssh and opts.expert_server_ssh.startswith("-"):
        parser.error("--expert-server-ssh must be an SSH destination")
    if opts.expert_server_service and not re.fullmatch(r"[A-Za-z0-9_][A-Za-z0-9_.@-]*", opts.expert_server_service):
        parser.error("--expert-server-service must be a systemd user unit name")
    if opts.expert_server_sha256 and not re.fullmatch(r"[0-9a-fA-F]{64}",opts.expert_server_sha256):
        parser.error("--expert-server-sha256 must be a SHA-256 hash")

    env = dict(os.environ)
    cfg = {}
    host = Host()
    try:
        if opts.config:
            cfg = json.loads(opts.config.read_text())
            env.update({key:str(value) for key,value in cfg.get("env",{}).items()})
        args = cfg.get("args",[])
        if opts.pid:
            proc = Path("/proc")/str(opts.pid)
            env = dict(entry.split("=",1) for entry in (proc/"environ").read_text(errors="surrogateescape").split("\0")
                       if "=" in entry)
            args = (proc/"cmdline").read_text(errors="surrogateescape").split("\0")
        opts.mmap_experts = opts.mmap_experts or option_from_args(args, "--mmap-experts") or "auto"
        if opts.backend is None:
            opts.backend = cfg.get("backend")
        if opts.backend is None:
            maps = host.read(f"/proc/{opts.pid}/maps") if opts.pid else None
            if maps and ("libamdhip64.so" in maps or "libcuda.so" in maps):
                opts.backend = "hip" if "libamdhip64.so" in maps else "cuda"
            else:
                opts.backend = "hip" if host.path("/sys/module/amdgpu").is_dir() else "cuda"
    except (OSError, ValueError, TypeError, AttributeError) as exc:
        parser.error(str(exc))
    findings = inspect(host, env, opts)
    if opts.startup:
        for entry in findings:
            if entry.status != "ok":
                print(f"ds4 doctor {entry.status.upper()} [{entry.check}] {entry.finding} ({entry.doc})", file=sys.stderr)
        return 0
    if opts.json:
        print(json.dumps([asdict(entry) for entry in findings],indent=2))
    else:
        for entry in findings:
            print(f"{entry.status.upper():4} [{entry.check}] {entry.finding}")
            print(f"     {entry.why} {entry.doc}")
            if entry.fix:
                print("     Run " + entry.fix.replace("\n", "\n         "))
    return int(any(entry.status == "fail" for entry in findings))


if __name__ == "__main__":
    raise SystemExit(main())
