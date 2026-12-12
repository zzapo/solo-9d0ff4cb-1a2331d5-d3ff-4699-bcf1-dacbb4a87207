"""试跑 HTTP 服务（仅依赖 Python 标准库）。

路由：
  GET  /healthz        健康检查 + 插件库 Build ID 清单
  POST /api/runs       提交一轮试跑
  GET  /               服务说明
"""
from __future__ import annotations

import json
import os
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from .build_id import ElfError, read_build_id
from .runner import ValidationError, WorkerError, execute_run

BASE_DIR = Path(__file__).resolve().parent.parent
WORKER_BIN = Path(os.environ.get("PROBE_WORKER_BIN", BASE_DIR / "bin" / "probe_worker"))
LIB_DIR = Path(os.environ.get("PROBE_LIB_DIR", BASE_DIR / "lib"))
MAX_BODY = 64 * 1024

# 题目规定的两路插件换算倍率，仅用于 /healthz 自描述
PROBE_FACTORS = {"A": 2, "B": 3}


class TrialHandler(BaseHTTPRequestHandler):
    server_version = "ProbeTrial/1.0"

    def _send_json(self, status: int, body: dict) -> None:
        data = json.dumps(body, ensure_ascii=False, indent=2).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def log_message(self, fmt: str, *args) -> None:  # 统一带时间戳的访问日志
        print(f"[{self.log_date_time_string()}] {self.address_string()} {fmt % args}", flush=True)

    def do_GET(self) -> None:  # noqa: N802 (BaseHTTPRequestHandler 命名)
        if self.path == "/healthz":
            libs = {}
            for ch in ("A", "B"):
                so = LIB_DIR / f"libprobe_{ch.lower()}.so"
                try:
                    libs[ch] = {
                        "library": str(so),
                        "factor": PROBE_FACTORS[ch],
                        "build_id": read_build_id(so),
                    }
                except (OSError, ElfError) as exc:
                    libs[ch] = {"library": str(so), "error": str(exc)}
            self._send_json(200, {
                "status": "ok",
                "worker": str(WORKER_BIN),
                "worker_exists": WORKER_BIN.is_file(),
                "libraries": libs,
            })
        elif self.path == "/":
            self._send_json(200, {
                "service": "拉压台测力探头试跑服务",
                "api": {"POST /api/runs": "提交试跑", "GET /healthz": "健康检查"},
                "payload_example": {
                    "mode": "mixed",
                    "load_order": ["A", "B"],
                    "operations": [
                        {"channel": "A", "operation": "convert", "raw_code": 10},
                        {"channel": "B", "operation": "convert", "raw_code": 10},
                        {"channel": "A", "operation": "tare", "raw_code": 4},
                        {"channel": "A", "operation": "convert", "raw_code": 10},
                        {"channel": "B", "operation": "convert", "raw_code": 10},
                    ],
                },
            })
        else:
            self._send_json(404, {"error": f"未知路径 {self.path}"})

    def do_POST(self) -> None:  # noqa: N802
        if self.path != "/api/runs":
            self._send_json(404, {"error": f"未知路径 {self.path}"})
            return
        try:
            length = int(self.headers.get("Content-Length", "0"))
        except ValueError:
            self._send_json(400, {"error": "Content-Length 非法"})
            return
        if length <= 0 or length > MAX_BODY:
            self._send_json(400, {"error": f"请求体长度需在 1..{MAX_BODY} 字节之间"})
            return
        raw = self.rfile.read(length)
        try:
            payload = json.loads(raw.decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError) as exc:
            self._send_json(400, {"error": f"请求体不是合法 JSON: {exc}"})
            return
        try:
            report = execute_run(payload, WORKER_BIN, LIB_DIR)
        except ValidationError as exc:
            self._send_json(400, {"error": str(exc)})
        except WorkerError as exc:
            self._send_json(500, {"error": f"试跑执行失败: {exc}"})
        else:
            self._send_json(200, report)


def main() -> None:
    host = os.environ.get("PROBE_HOST", "0.0.0.0")
    port = int(os.environ.get("PROBE_PORT", "8080"))
    if not WORKER_BIN.is_file():
        raise SystemExit(f"找不到 worker ELF: {WORKER_BIN}，请先执行 make")
    httpd = ThreadingHTTPServer((host, port), TrialHandler)
    httpd.daemon_threads = True
    print(f"试跑服务监听 http://{host}:{port} "
          f"(worker={WORKER_BIN}, lib_dir={LIB_DIR})", flush=True)
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        httpd.server_close()


if __name__ == "__main__":
    main()
