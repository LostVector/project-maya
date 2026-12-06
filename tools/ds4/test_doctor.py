"""Exercise the doctor against fake proc/sys trees and read-only probe responses."""

from argparse import Namespace
import contextlib
import io
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from tools.ds4 import doctor


class DoctorTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.host = doctor.Host(self.root)
        self.options = Namespace(pid=None, buffer_gb=10, mmap_experts="off", read_only_files=False,
                                 observe_pcie=False, startup=False, backend="hip",
                                 repository=None, expected_extra_gib=2,
                                 expert_server_interface="eth1", expert_server_ssh=None, expert_server_service=None, expert_server_sha256=None)
        self.env = {"MAYA_DS4_ARENA_MLOCK":"1", "DS4_WARM_CAP_GB":"200", "HSA_USE_SVM":"0"}
        self.put("/proc/meminfo", "MemAvailable: 270000000 kB\nSwapTotal: 8388608 kB\n")
        self.put("/proc/self/limits", "Max locked memory       unlimited            unlimited            bytes")
        self.put("/proc/sys/vm/compact_unevictable_allowed", "0")
        self.put("/proc/sys/vm/swappiness", "60")
        self.put("/sys/kernel/mm/transparent_hugepage/enabled", "always [madvise] never")
        self.put("/sys/kernel/mm/transparent_hugepage/defrag", "always defer [madvise] never")

    def put(self, path, text):
        output = self.root / path.lstrip("/")
        output.parent.mkdir(parents=True,exist_ok=True)
        output.write_text(text)
        return output

    def findings(self):
        return {item.check:item for item in doctor.inspect(self.host,self.env,self.options,platform="linux")}

    def test_memlock_insufficient_limit_and_exact_fix(self):
        self.put("/proc/self/limits","Max locked memory 8388608 unlimited bytes")
        check=self.findings()["memlock"]
        self.assertEqual(check.status,"fail")
        self.assertIn("prlimit",check.fix)
        self.assertIn("buffer budget",check.finding)

    def test_memlock_unlimited(self):
        self.assertEqual(self.findings()["memlock"].status,"ok")

    def test_large_copied_arena_without_mlock(self):
        self.env["MAYA_DS4_ARENA_MLOCK"]="0"
        checks=self.findings()
        self.assertEqual(checks["memlock"].status,"warn")
        self.assertIn("MGLRU",checks["memlock"].why)
        self.assertNotIn("compaction",checks)
        self.options.mmap_experts="on"
        self.assertNotIn("memlock",self.findings())

    def test_compaction_enabled_with_locking(self):
        self.put("/proc/sys/vm/compact_unevictable_allowed","1")
        check=self.findings()["compaction"]
        self.assertEqual(check.status,"warn")
        self.assertEqual(check.fix,"sudo sysctl -w vm.compact_unevictable_allowed=0")

    def test_compaction_unavailable_is_unverified(self):
        self.host.path("/proc/sys/vm/compact_unevictable_allowed").unlink()
        self.assertEqual(self.findings()["compaction"].status,"warn")

    def test_swap_swappiness_and_thp(self):
        checks=self.findings()
        self.assertEqual(checks["swap"].status,"ok")
        self.assertIn("8.0 GiB",checks["swap"].finding)
        self.assertIn("swappiness=60",checks["swap"].finding)
        self.assertIn("enabled=madvise, defrag=madvise",checks["thp"].finding)

    def test_headroom_and_running_lock_credit(self):
        self.put("/proc/meminfo","MemAvailable: 40500000 kB\nSwapTotal: 8388608 kB")
        self.assertEqual(self.findings()["headroom"].status,"warn")
        self.options.pid=123
        self.put("/proc/123/limits","Max locked memory unlimited unlimited bytes")
        self.put("/proc/123/status","VmLck: 204470096 kB\nVmSwap: 0 kB")
        checks=self.findings()
        self.assertEqual(checks["headroom"].status,"ok")
        self.assertIn("VmSwap 0.0 GiB",checks["swap"].finding)

    def test_read_only_registration_with_svm_disabled(self):
        self.options.read_only_files=True
        self.assertEqual(self.findings()["hsa-svm"].status,"warn")
        self.env["HSA_USE_SVM"]="1"
        self.assertEqual(self.findings()["hsa-svm"].status,"ok")

    def test_pcie_only_marks_downtraining_during_observed_load(self):
        device="/sys/bus/pci/devices/0000:03:00.0"
        for field,value in {"vendor":"0x1002","class":"0x030000","current_link_speed":"8.0 GT/s PCIe",
                            "max_link_speed":"32.0 GT/s PCIe","current_link_width":"8","max_link_width":"16",
                            "gpu_busy_percent":"87"}.items():
            self.put(f"{device}/{field}",value)
        self.assertIn("idle, unverified",self.findings()["pcie"].finding)
        self.options.observe_pcie=True
        self.host.sleep=lambda _: None
        self.assertEqual(self.findings()["pcie"].status,"warn")
        self.put(f"{device}/current_link_speed","32.0 GT/s PCIe")
        self.put(f"{device}/current_link_width","16")
        self.assertEqual(self.findings()["pcie"].status,"ok")
        self.put(f"{device}/gpu_busy_percent","0")
        self.assertIn("idle, unverified",self.findings()["pcie"].finding)

    def test_disk_reserve_helper(self):
        self.options.repository=self.root
        self.assertNotIn("disk",self.findings())
        checker=self.put("/tools/check_storage.py","# synthetic disk checker")
        self.host.run=lambda args,**_: subprocess.CompletedProcess(args,1,'{"allowed": false}',"")
        check=self.findings()["disk"]
        self.assertEqual(check.status,"fail")
        self.assertIn(str(checker), check.fix)
        self.assertIn("--expected-extra-gib 2",check.fix)

    def test_expert_server_ssh_fingerprint_rtt_and_ports(self):
        sha="a"*64
        self.env.update(MAYA_DS4_EXPERT_SERVER_PEER="fe80::1",MAYA_DS4_EXPERT_SERVER_PP_PEER="fe80::1")
        self.options.expert_server_ssh="expert_server"
        self.options.expert_server_service="worker.service"
        self.options.expert_server_sha256=sha

        def run(args,**_):
            if args[0]=="ping":
                self.assertEqual(args[-1],"fe80::1%eth1")
                return subprocess.CompletedProcess(args,0,"rtt min/avg/max/mdev = 0.1/0.2/0.3/0.4 ms","")
            self.assertIn("StrictHostKeyChecking=yes",args)
            return subprocess.CompletedProcess(args,0,sha+" /proc/10/exe\n"
                                              "LISTEN 0 8 [::]:45782 [::]:*\n"
                                              "LISTEN 0 8 [::]:45821 [::]:*\n"
                                              f"amdgpu-dpm /sys/bus/pci/drivers/amdgpu/0000:c5:00.0 {level[0]}\n","")
        level=["high"]
        self.host.run=run
        matches=self.findings()
        self.assertEqual(matches["expert-server"].status,"ok")
        self.assertEqual(matches["expert-server-gpu-power"].status,"ok")
        level[0]="auto"
        power=self.findings()["expert-server-gpu-power"]
        self.assertEqual(power.status,"warn")
        self.assertIn("0000:c5:00.0=auto",power.finding)
        self.assertIn("echo high | sudo tee /sys/bus/pci/drivers/amdgpu/0000:c5:00.0/power_dpm_force_performance_level",power.fix)
        self.assertTrue(power.fix.startswith("ssh expert_server "))
        level[0]="high"
        self.assertIn("0.2 ms",matches["expert-server-rtt"].finding)
        self.options.expert_server_sha256="b"*64
        self.assertEqual(self.findings()["expert-server"].status,"warn")

    def test_expert_server_ping_uses_the_configured_interface(self):
        pinged=[]
        self.options.expert_server_interface=None
        self.env.update(MAYA_DS4_EXPERT_SERVER_PEER="fe80::1")
        self.host.run=lambda args,**_:(pinged.append(args[-1]),subprocess.CompletedProcess(args,1,"",""))[1]
        self.findings()
        self.assertEqual(pinged,["fe80::1%thunderbolt0"])
        pinged.clear()
        self.env["MAYA_DS4_EXPERT_SERVER_INTERFACE"]="enp5s0"
        self.findings()
        self.assertEqual(pinged,["fe80::1%enp5s0"])

    def test_expert_server_unreachable_retains_read_only_fix(self):
        self.env["MAYA_DS4_EXPERT_SERVER_PEER"]="192.0.2.42"
        self.host.run=lambda args,**_:subprocess.CompletedProcess(args,1,"","")
        self.assertEqual(self.findings()["expert-server-rtt"].status,"warn")
        self.assertIn("ping",self.findings()["expert-server-rtt"].fix)

    def test_expert_server_names_before_the_rename(self):
        self.assertEqual(doctor.expert_server_assignment({"MAYA_DS4_USB4_PEER":"fe80::1"},"PEER"),"fe80::1")
        self.assertEqual(doctor.expert_server_assignment({"DS4_EVO_PP_PORT":"45821"},"PP_PORT"),"45821")
        self.assertEqual(doctor.expert_server_assignment({"MAYA_DS4_EXPERT_SERVER_PEER":"fe80::2",
                                                          "MAYA_DS4_USB4_PEER":"fe80::1"},"PEER"),"fe80::2")
        self.assertIsNone(doctor.expert_server_assignment({"MAYA_DS4_USB4_PP_PEER":"fe80::1"},"PP_PEER"))
        err=io.StringIO()
        with contextlib.redirect_stderr(err), self.assertRaises(SystemExit):
            doctor.main(["--evo-sha256","not-a-hash"])
        self.assertIn("--expert-server-sha256 must be a SHA-256 hash",err.getvalue())

    def test_amdgpu_build_disambiguation(self):
        self.put("/sys/module/amdgpu/srcversion",doctor.DRIVER_V3)
        self.put("/sys/module/amdgpu/parameters/kfd_userptr_pin","N")
        self.assertIn("known v3 test patch",self.findings()["amdgpu"].finding)
        self.assertIn("kfd_userptr_pin=N",self.findings()["amdgpu"].finding)
        self.put("/sys/module/amdgpu/srcversion","other")
        self.host.path("/sys/module/amdgpu/parameters/kfd_userptr_pin").unlink()
        self.assertIn("exact build unverified",self.findings()["amdgpu"].finding)

    def test_non_hip_and_non_linux_gates(self):
        self.options.backend="cuda"
        self.assertEqual(set(self.findings()),{"platform"})
        self.options.backend="hip"
        self.assertEqual([r.check for r in doctor.inspect(self.host,self.env,self.options,platform="win32")],["platform"])

    def test_startup_prints_only_warn_and_fail_without_running_probes(self):
        self.put("/proc/sys/vm/compact_unevictable_allowed","1")
        self.put("/proc/self/limits","Max locked memory 8388608 unlimited bytes")
        self.options.startup=True
        self.env["MAYA_DS4_EXPERT_SERVER_PEER"]="192.0.2.42"
        self.host.run=lambda *_a,**_k: self.fail("Startup must not probe the network")
        out=io.StringIO()
        with patch.object(doctor,"Host",return_value=self.host), patch.dict("os.environ",self.env,clear=True), \
                contextlib.redirect_stderr(out):
            self.assertEqual(doctor.main(["--startup","--backend","hip","--mmap-experts","off"]),0)
        lines=out.getvalue().splitlines()
        self.assertEqual(len(lines),2)
        self.assertTrue(lines[0].startswith("ds4 doctor FAIL [memlock]"))
        self.assertTrue(lines[1].startswith("ds4 doctor WARN [compaction]"))


if __name__ == "__main__":
    unittest.main()
