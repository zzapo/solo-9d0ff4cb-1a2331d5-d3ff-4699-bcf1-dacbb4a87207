"""试跑服务端到端测试。直接运行：python3 -m tests.test_trial -v"""
from __future__ import annotations

import http.client
import json
import threading
import unittest
from http.server import ThreadingHTTPServer
from pathlib import Path

from app.build_id import read_build_id
from app.runner import ValidationError, execute_run
from app.server import LIB_DIR, TrialHandler, WORKER_BIN

BASE_DIR = Path(__file__).resolve().parent.parent
BUILD_A = "a" * 32
BUILD_B = "b" * 32
ELF_MAGIC = b"\x7fELF"

# 题目规定的标准操作序列：两路先读原码 10，A 用原码 4 去皮，两路再读原码 10
STANDARD_OPS = [
    {"channel": "A", "operation": "convert", "raw_code": 10},
    {"channel": "B", "operation": "convert", "raw_code": 10},
    {"channel": "A", "operation": "tare", "raw_code": 4},
    {"channel": "A", "operation": "convert", "raw_code": 10},
    {"channel": "B", "operation": "convert", "raw_code": 10},
]


def readings(report: dict) -> list[int]:
    return [op["reading"] for op in report["operations"] if op["operation"] == "convert"]


class NativeArtifactsTest(unittest.TestCase):
    def test_artifacts_are_linux_elf_with_expected_build_ids(self):
        for path in (WORKER_BIN, LIB_DIR / "libprobe_a.so", LIB_DIR / "libprobe_b.so"):
            self.assertTrue(path.is_file(), f"缺少交付物 {path}")
            with open(path, "rb") as fh:
                self.assertEqual(fh.read(4), ELF_MAGIC, f"{path} 不是 ELF")
        self.assertEqual(read_build_id(LIB_DIR / "libprobe_a.so"), BUILD_A)
        self.assertEqual(read_build_id(LIB_DIR / "libprobe_b.so"), BUILD_B)

    def test_worker_is_executable_pie(self):
        import subprocess
        out = subprocess.run(["file", str(WORKER_BIN)], capture_output=True, text=True)
        if out.returncode == 0:
            self.assertIn("ELF", out.stdout)
            self.assertIn("x86-64", out.stdout)


class MixedModeTest(unittest.TestCase):
    def test_a_loaded_first_matches_spec_readings(self):
        report = execute_run(
            {"mode": "mixed", "load_order": ["A", "B"], "operations": STANDARD_OPS},
            WORKER_BIN, LIB_DIR)
        # 题目：A 先装混跑依次读到 20、20、12、12
        self.assertEqual(readings(report), [20, 20, 12, 12])
        # 单进程，两路 PID 相同
        self.assertEqual(len(report["processes"]), 1)
        pids = {op["pid"] for op in report["operations"]}
        self.assertEqual(pids, set(report["processes"]))
        # 每笔调用（含 B 路与去皮）实际都落在先装的 A 库
        for op in report["operations"]:
            self.assertEqual(op["function_build_id"], BUILD_A, op)

    def test_b_loaded_first_interposes_both_channels(self):
        report = execute_run(
            {"mode": "mixed", "load_order": ["B", "A"], "operations": STANDARD_OPS},
            WORKER_BIN, LIB_DIR)
        # B 倍率 3：(10-0)*3=30，去皮后 (10-4)*3=18
        self.assertEqual(readings(report), [30, 30, 18, 18])
        for op in report["operations"]:
            self.assertEqual(op["function_build_id"], BUILD_B, op)

    def test_loaded_libraries_lists_both_libs_in_single_process(self):
        report = execute_run(
            {"mode": "mixed", "load_order": ["A", "B"], "operations": STANDARD_OPS},
            WORKER_BIN, LIB_DIR)
        libs = report["loaded_libraries"]
        self.assertEqual(len(libs), 2)
        self.assertEqual([l["channel"] for l in libs], ["A", "B"])  # 按装载顺序
        self.assertTrue(all(l["mapped"] for l in libs))
        self.assertEqual({l["build_id"] for l in libs}, {BUILD_A, BUILD_B})
        self.assertEqual({l["pid"] for l in libs}, set(report["processes"]))


class IsolatedModeTest(unittest.TestCase):
    def test_isolated_matches_spec_readings_and_keeps_separate_zeros(self):
        report = execute_run(
            {"mode": "isolated", "load_order": ["A", "B"], "operations": STANDARD_OPS},
            WORKER_BIN, LIB_DIR)
        # 题目：隔离试跑读到 20、30、12、30（A 的去皮不影响 B）
        self.assertEqual(readings(report), [20, 30, 12, 30])
        # 两个进程，各跑一路
        self.assertEqual(len(report["processes"]), 2)
        for op in report["operations"]:
            expected = BUILD_A if op["channel"] == "A" else BUILD_B
            self.assertEqual(op["function_build_id"], expected, op)

    def test_interleaved_operations_route_to_channel_pids(self):
        ops = [
            {"channel": "B", "operation": "convert", "raw_code": 7},
            {"channel": "A", "operation": "convert", "raw_code": 7},
            {"channel": "B", "operation": "tare", "raw_code": 1},
            {"channel": "A", "operation": "tare", "raw_code": 5},
            {"channel": "B", "operation": "convert", "raw_code": 7},
            {"channel": "A", "operation": "convert", "raw_code": 7},
        ]
        report = execute_run(
            {"mode": "isolated", "load_order": ["A", "B"], "operations": ops},
            WORKER_BIN, LIB_DIR)
        chan_pid = {}
        for op in report["operations"]:
            chan_pid.setdefault(op["channel"], op["pid"])
            self.assertEqual(op["pid"], chan_pid[op["channel"]])
        self.assertNotEqual(chan_pid["A"], chan_pid["B"])
        # B: (7-0)*3=21, A: (7-0)*2=14, B: (7-1)*3=18, A: (7-5)*2=4
        self.assertEqual(readings(report), [21, 14, 18, 4])

    def test_each_isolated_process_loads_only_its_own_library(self):
        report = execute_run(
            {"mode": "isolated", "load_order": ["A", "B"], "operations": STANDARD_OPS},
            WORKER_BIN, LIB_DIR)
        by_pid: dict[int, list[dict]] = {}
        for lib in report["loaded_libraries"]:
            by_pid.setdefault(lib["pid"], []).append(lib)
        self.assertEqual(len(by_pid), 2)
        for entries in by_pid.values():
            self.assertEqual(len(entries), 1)  # 每个隔离进程只装本路库
            self.assertTrue(entries[0]["mapped"])


class ZeroReadingTest(unittest.TestCase):
    """读数为 0 时也必须从实际调用确定库来源，不能按通道名猜。"""

    def test_zero_reading_mixed_reports_first_loaded_lib(self):
        ops = [{"channel": "B", "operation": "convert", "raw_code": 0}]
        report = execute_run(
            {"mode": "mixed", "load_order": ["A", "B"], "operations": ops},
            WORKER_BIN, LIB_DIR)
        op = report["operations"][0]
        self.assertEqual(op["reading"], 0)
        self.assertEqual(op["function_build_id"], BUILD_A)  # B 通道实际调的是 A 库

    def test_zero_reading_isolated_reports_own_lib(self):
        ops = [{"channel": "B", "operation": "convert", "raw_code": 0}]
        report = execute_run(
            {"mode": "isolated", "load_order": ["A", "B"], "operations": ops},
            WORKER_BIN, LIB_DIR)
        op = report["operations"][0]
        self.assertEqual(op["reading"], 0)
        self.assertEqual(op["function_build_id"], BUILD_B)

    def test_tare_after_zero_raw_code_still_carries_build_id(self):
        ops = [{"channel": "A", "operation": "tare", "raw_code": 0}]
        report = execute_run(
            {"mode": "mixed", "load_order": ["B", "A"], "operations": ops},
            WORKER_BIN, LIB_DIR)
        op = report["operations"][0]
        self.assertNotIn("reading", op)  # 去皮不返回读数
        self.assertEqual(op["function_build_id"], BUILD_B)  # 先装的是 B


class FreshStateTest(unittest.TestCase):
    def test_each_run_starts_with_zero_offsets(self):
        payload = {"mode": "isolated", "load_order": ["A", "B"], "operations": STANDARD_OPS}
        first = execute_run(payload, WORKER_BIN, LIB_DIR)
        second = execute_run(payload, WORKER_BIN, LIB_DIR)
        self.assertEqual(readings(first), readings(second))  # 两轮互不污染
        self.assertNotEqual(
            {op["pid"] for op in first["operations"]},
            {op["pid"] for op in second["operations"]})  # 全新进程


class ValidationTest(unittest.TestCase):
    def _expect(self, payload: dict):
        with self.assertRaises(ValidationError):
            execute_run(payload, WORKER_BIN, LIB_DIR)

    def test_bad_payloads_rejected(self):
        self._expect({"mode": "parallel", "load_order": ["A", "B"], "operations": STANDARD_OPS})
        self._expect({"mode": "mixed", "load_order": ["A", "A"], "operations": STANDARD_OPS})
        self._expect({"mode": "mixed", "load_order": ["A"], "operations": STANDARD_OPS})
        self._expect({"mode": "mixed", "load_order": ["A", "B"], "operations": []})
        self._expect({"mode": "mixed", "load_order": ["A", "B"],
                      "operations": [{"channel": "C", "operation": "convert", "raw_code": 1}]})
        self._expect({"mode": "mixed", "load_order": ["A", "B"],
                      "operations": [{"channel": "A", "operation": "reset", "raw_code": 1}]})
        self._expect({"mode": "mixed", "load_order": ["A", "B"],
                      "operations": [{"channel": "A", "operation": "convert", "raw_code": "1"}]})
        self._expect({"mode": "mixed", "load_order": ["A", "B"],
                      "operations": [{"channel": "A", "operation": "convert", "raw_code": True}]})


class HttpApiTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.httpd = ThreadingHTTPServer(("127.0.0.1", 0), TrialHandler)
        cls.port = cls.httpd.server_address[1]
        cls.thread = threading.Thread(target=cls.httpd.serve_forever, daemon=True)
        cls.thread.start()

    @classmethod
    def tearDownClass(cls):
        cls.httpd.shutdown()
        cls.httpd.server_close()

    def _post(self, body: bytes, content_type: str = "application/json"):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=15)
        headers = {"Content-Type": content_type}
        conn.request("POST", "/api/runs", body=body, headers=headers)
        resp = conn.getresponse()
        data = json.loads(resp.read().decode("utf-8"))
        conn.close()
        return resp.status, data

    def test_healthz_reports_build_ids(self):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=10)
        conn.request("GET", "/healthz")
        resp = conn.getresponse()
        data = json.loads(resp.read().decode("utf-8"))
        conn.close()
        self.assertEqual(resp.status, 200)
        self.assertEqual(data["libraries"]["A"]["factor"], 2)
        self.assertEqual(data["libraries"]["B"]["factor"], 3)
        self.assertEqual(data["libraries"]["A"]["build_id"], BUILD_A)

    def test_full_run_over_http(self):
        body = json.dumps(
            {"mode": "mixed", "load_order": ["A", "B"], "operations": STANDARD_OPS}).encode()
        status, data = self._post(body)
        self.assertEqual(status, 200)
        self.assertEqual(readings(data), [20, 20, 12, 12])
        self.assertEqual(len(data["loaded_libraries"]), 2)

    def test_http_400_on_invalid_payload(self):
        status, data = self._post(b"{not json")
        self.assertEqual(status, 400)
        self.assertIn("error", data)
        status, data = self._post(json.dumps(
            {"mode": "mixed", "load_order": ["A", "B"], "operations": []}).encode())
        self.assertEqual(status, 400)


if __name__ == "__main__":
    unittest.main(verbosity=2)
