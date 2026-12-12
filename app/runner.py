"""probe_worker 子进程编排。

混跑：一个 worker 进程，按调用方给定的插件装载顺序装入 A、B 两套库。
隔离：每个通道一个 worker 进程，只装入本路插件；操作按提交顺序交错分发，
      各进程独立保留自己的零点。

worker 通过 stdin/stdout 上的 TSV 行协议通信（见 native/worker.c）。
"""
from __future__ import annotations

import json
import os
import select
import subprocess
from dataclasses import dataclass, field
from pathlib import Path

VALID_CHANNELS = ("A", "B")
VALID_MODES = ("mixed", "isolated")
VALID_OPS = ("tare", "convert")


class ValidationError(ValueError):
    """请求参数不合法（映射为 HTTP 400）。"""


class WorkerError(RuntimeError):
    """worker 进程故障或协议错误（映射为 HTTP 500）。"""


@dataclass
class WorkerProcess:
    channel: str
    proc: subprocess.Popen
    ready: dict
    stderr_tail: list[str] = field(default_factory=list)

    def _readline(self, timeout: float) -> bytes:
        assert self.proc.stdout is not None
        fd = self.proc.stdout.fileno()
        ready, _, _ = select.select([fd], [], [], timeout)
        if not ready:
            raise WorkerError(f"通道 {self.channel} 的 worker 响应超时")
        line = self.proc.stdout.readline()
        if not line:
            err = "；".join(self.stderr_tail[-5:]) or "进程无输出退出"
            raise WorkerError(f"通道 {self.channel} 的 worker 提前退出（{err}）")
        return line

    def send_op(self, channel: str, operation: str, raw_code: int,
                timeout: float = 10.0) -> dict:
        assert self.proc.stdin is not None
        self.proc.stdin.write(f"OP\t{channel}\t{operation}\t{raw_code}\n")
        self.proc.stdin.flush()
        line = self._readline(timeout).rstrip("\n")
        kind, _, payload = line.partition("\t")
        try:
            msg = json.loads(payload)
        except json.JSONDecodeError as exc:
            raise WorkerError(f"worker 返回了无法解析的行: {line!r}") from exc
        if kind == "ERROR":
            raise WorkerError(f"worker 错误[{msg.get('stage')}]: {msg.get('message')}")
        if kind != "RESULT":
            raise WorkerError(f"worker 返回了意外的消息类型: {kind!r}")
        return msg

    def close(self) -> None:
        if self.proc.stdin and not self.proc.stdin.closed:
            try:
                self.proc.stdin.close()
            except BrokenPipeError:
                pass
        try:
            self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
        if self.proc.stderr:
            tail = self.proc.stderr.read().strip()
            if tail:
                self.stderr_tail.extend(tail.splitlines()[-10:])
            self.proc.stderr.close()
        if self.proc.stdout:
            self.proc.stdout.close()


def _start_worker(worker_bin: Path, argv: list[str], channel: str) -> WorkerProcess:
    try:
        proc = subprocess.Popen(
            [str(worker_bin), *argv],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            bufsize=1,
        )
    except OSError as exc:
        raise WorkerError(f"无法启动 worker {worker_bin}: {exc}") from exc

    assert proc.stdout is not None
    fd = proc.stdout.fileno()
    ready, _, _ = select.select([fd], [], [], 10.0)
    if not ready:
        proc.kill()
        raise WorkerError(f"通道 {channel} 的 worker 启动超时")
    line = proc.stdout.readline()
    if not line:
        err = proc.stderr.read() if proc.stderr else ""
        proc.wait()
        raise WorkerError(f"worker 启动失败：{err.strip() or '无输出'}")
    kind, _, payload = line.rstrip("\n").partition("\t")
    if kind == "ERROR":
        proc.wait()
        raise WorkerError(f"worker 初始化错误: {payload}")
    if kind != "READY":
        proc.kill()
        raise WorkerError(f"worker 未返回 READY，实际返回: {line!r}")
    try:
        info = json.loads(payload)
    except json.JSONDecodeError as exc:
        proc.kill()
        raise WorkerError(f"READY 行无法解析: {line!r}") from exc
    return WorkerProcess(channel=channel, proc=proc, ready=info)


def _validate_payload(payload: dict) -> tuple[str, list[str], list[dict]]:
    if not isinstance(payload, dict):
        raise ValidationError("请求体必须是 JSON 对象")

    mode = payload.get("mode")
    if mode not in VALID_MODES:
        raise ValidationError(f"mode 必须是 {VALID_MODES} 之一")

    load_order = payload.get("load_order")
    if (not isinstance(load_order, list) or len(load_order) != 2
            or any(c not in VALID_CHANNELS for c in load_order)
            or len(set(load_order)) != 2):
        raise ValidationError("load_order 必须是且仅是 ['A', 'B'] 的一个排列")

    operations = payload.get("operations")
    if not isinstance(operations, list) or not operations:
        raise ValidationError("operations 必须是非空数组")
    for i, op in enumerate(operations):
        if not isinstance(op, dict):
            raise ValidationError(f"operations[{i}] 必须是对象")
        if op.get("channel") not in VALID_CHANNELS:
            raise ValidationError(f"operations[{i}].channel 必须是 A 或 B")
        if op.get("operation") not in VALID_OPS:
            raise ValidationError(f"operations[{i}].operation 必须是 tare 或 convert")
        if not isinstance(op.get("raw_code"), int) or isinstance(op.get("raw_code"), bool):
            raise ValidationError(f"operations[{i}].raw_code 必须是整数")
    return mode, load_order, operations


def execute_run(payload: dict, worker_bin: Path, lib_dir: Path) -> dict:
    """执行一轮试跑并返回报告字典。每轮都是全新 worker，零点天然归零。"""
    mode, load_order, operations = _validate_payload(payload)

    libs = {
        "A": lib_dir / "libprobe_a.so",
        "B": lib_dir / "libprobe_b.so",
    }
    for ch, path in libs.items():
        if not path.is_file():
            raise WorkerError(f"通道 {ch} 的插件库不存在: {path}")

    workers: dict[str, WorkerProcess] = {}
    try:
        if mode == "mixed":
            argv = ["mixed"]
            for ch in load_order:
                argv.extend(["--lib", f"{ch}:{libs[ch].resolve()}"])
            wp = _start_worker(worker_bin, argv, "mixed")
            workers = {"A": wp, "B": wp}  # 同一进程承载两路
        else:
            for ch in VALID_CHANNELS:
                argv = ["isolated", "--channel", ch, "--lib", str(libs[ch].resolve())]
                workers[ch] = _start_worker(worker_bin, argv, ch)

        # 汇总实际装入的库（来自 worker 的 READY 自报，含 /proc/self/maps 核对）
        # 按本次装载顺序逐进程列出；同一 PID 内同一文件（硬链接）只列先装的一项。
        seen: set[tuple[int, str]] = set()
        loaded_libraries: list[dict] = []
        for wp in (workers.values() if mode == "mixed"
                   else [workers[c] for c in load_order]):
            for entry in wp.ready.get("loaded_libraries", []):
                key = (wp.ready["pid"], entry["path"])
                if key in seen:
                    continue
                seen.add(key)
                loaded_libraries.append({
                    "pid": wp.ready["pid"],
                    "channel": entry["channel"],
                    "path": entry["path"],
                    "build_id": entry["build_id"],
                    "mapped": entry["mapped"],
                })

        results: list[dict] = []
        for seq, op in enumerate(operations):
            wp = workers[op["channel"]]
            msg = wp.send_op(op["channel"], op["operation"], op["raw_code"])
            # 服务侧兜底核对：结果里的 PID 必须与实际执行进程一致
            if msg["pid"] != wp.proc.pid:
                raise WorkerError(
                    f"第 {seq} 笔操作 PID 不一致：报告 {msg['pid']} / 进程 {wp.proc.pid}")
            item = {
                "seq": seq,
                "channel": op["channel"],
                "operation": op["operation"],
                "raw_code": op["raw_code"],
                "pid": msg["pid"],
                "function_build_id": msg["function_build_id"],
            }
            if op["operation"] == "convert":
                item["reading"] = msg["reading"]  # 读数为 0 也照样返回，来源仍看 Build ID
            results.append(item)

        pids = sorted({wp.ready["pid"] for wp in workers.values()})
        return {
            "mode": mode,
            "load_order": load_order,
            "processes": pids,
            "loaded_libraries": loaded_libraries,
            "operations": results,
        }
    finally:
        closed: set[int] = set()
        for wp in workers.values():
            if id(wp) in closed:
                continue
            closed.add(id(wp))
            wp.close()
