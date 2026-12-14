#!/usr/bin/env python3
"""
Automated SIGKILL (kill -9) crash-recovery and truncated-tail consistency test
for mini_kv_server.

Zero third-party dependencies (uses Python stdlib + redis-benchmark).
"""

import argparse
import os
import random
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Dict, List, Optional, Tuple


# ========================= Minimal RESP2 Client ========================= #

class RespClient:
    def __init__(self, host: str, port: int, timeout: float = 5.0) -> None:
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.rfile = self.sock.makefile("rb")

    def close(self) -> None:
        try:
            self.rfile.close()
        finally:
            self.sock.close()

    def __enter__(self) -> "RespClient":
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    def cmd(self, *args: str):
        parts = [f"*{len(args)}\r\n".encode()]
        for a in args:
            b = a.encode("utf-8")
            parts.append(f"${len(b)}\r\n".encode())
            parts.append(b)
            parts.append(b"\r\n")
        self.sock.sendall(b"".join(parts))
        return self._read_reply()

    def _readline(self) -> bytes:
        line = self.rfile.readline()
        if not line.endswith(b"\r\n"):
            raise RuntimeError(f"Unexpected EOF or malformed RESP line: {line!r}")
        return line[:-2]

    def _read_reply(self):
        line = self._readline()
        prefix = line[:1]
        body = line[1:]
        if prefix == b"+":
            return body.decode("utf-8")
        if prefix == b"-":
            raise RuntimeError(f"Server returned RESP error: {body.decode('utf-8', 'replace')}")
        if prefix == b":":
            return int(body)
        if prefix == b"$":
            length = int(body)
            if length == -1:
                return None
            data = self.rfile.read(length + 2)
            if len(data) != length + 2 or not data.endswith(b"\r\n"):
                raise RuntimeError("Malformed RESP bulk string")
            return data[:-2].decode("utf-8", "replace")
        raise RuntimeError(f"Unsupported RESP prefix: {prefix!r}")


# ==================== Ground-Truth AOF Frame Parser ===================== #

def parse_resp_array(payload: bytes) -> Optional[List[str]]:
    if not payload.startswith(b"*"):
        return None
    pos = 1
    end = payload.find(b"\r\n", pos)
    if end == -1:
        return None
    argc = int(payload[pos:end])
    pos = end + 2
    out: List[str] = []
    for _ in range(argc):
        if pos >= len(payload) or payload[pos : pos + 1] != b"$":
            return None
        pos += 1
        end = payload.find(b"\r\n", pos)
        if end == -1:
            return None
        blen = int(payload[pos:end])
        pos = end + 2
        if pos + blen + 2 > len(payload) or payload[pos + blen : pos + blen + 2] != b"\r\n":
            return None
        out.append(payload[pos : pos + blen].decode("utf-8", "replace"))
        pos += blen + 2
    if pos != len(payload):
        return None
    return out


def compute_aof_ground_truth(aof_path: Path) -> Tuple[Dict[str, Tuple[str, Optional[int]]], int, int]:
    """
    Parse all valid complete 4-byte length-prefixed frames in aof_path.
    Returns (kv_map: key -> (value, expire_at_ms), valid_records, valid_bytes).
    """
    raw = aof_path.read_bytes()
    offset = 0
    records = 0
    kv: Dict[str, Tuple[str, Optional[int]]] = {}

    while offset < len(raw):
        if offset + 4 > len(raw):
            break
        frame_len = struct.unpack("<I", raw[offset : offset + 4])[0]
        if frame_len == 0 or offset + 4 + frame_len > len(raw):
            break
        payload = raw[offset + 4 : offset + 4 + frame_len]
        args = parse_resp_array(payload)
        if args is None or not args:
            break

        cmd = args[0].upper()
        if cmd == "SET" and len(args) == 3:
            kv[args[1]] = (args[2], None)
        elif cmd == "SET" and len(args) == 5 and args[3].upper() == "PXAT":
            kv[args[1]] = (args[2], int(args[4]))
        elif cmd == "DEL" and len(args) >= 2:
            for k in args[1:]:
                kv.pop(k, None)
        elif cmd == "PEXPIREAT" and len(args) == 3:
            if args[1] in kv:
                kv[args[1]] = (kv[args[1]][0], int(args[2]))
        else:
            raise AssertionError(f"Unexpected command in AOF frame #{records}: {args!r}")

        offset += 4 + frame_len
        records += 1

    return kv, records, offset


# ========================= Server Lifecycle Helpers ===================== #

def wait_server_ready(host: str, port: int, proc: subprocess.Popen, timeout: float = 10.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            out, err = proc.communicate()
            raise RuntimeError(
                f"Server exited prematurely (code={proc.returncode})\nSTDOUT:\n{out}\nSTDERR:\n{err}"
            )
        try:
            with RespClient(host, port, timeout=0.5) as c:
                if c.cmd("PING") == "PONG":
                    return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError(f"Timed out waiting for server on {host}:{port}")


def start_server(
    binary: str, port: int, threads: int, aof_path: Path, fsync: str
) -> subprocess.Popen:
    cmd = [
        binary,
        "--port", str(port),
        "--threads", str(threads),
        "--aof", str(aof_path),
        "--fsync", fsync,
    ]
    proc = subprocess.Popen(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    wait_server_ready("127.0.0.1", port, proc)
    return proc


def stop_server_gracefully(proc: subprocess.Popen, timeout: float = 10.0) -> Tuple[str, str]:
    if proc.poll() is None:
        proc.send_signal(signal.SIGINT)
    out, err = proc.communicate(timeout=timeout)
    if proc.returncode != 0:
        raise AssertionError(
            f"Server graceful exit failed (rc={proc.returncode})\nSTDOUT:\n{out}\nSTDERR:\n{err}"
        )
    return out, err


def kill_server_hard(proc: subprocess.Popen) -> None:
    if proc.poll() is None:
        os.kill(proc.pid, signal.SIGKILL)
        proc.wait(timeout=5.0)


# ============================== Test Cases ============================== #

def test_sigkill_mid_benchmark(binary: str, port: int, threads: int, workdir: Path) -> Path:
    print("\n=== [Test 1] SIGKILL mid redis-benchmark + full ground-truth verification ===")
    aof_path = workdir / "crash_bench.aof"
    aof_path.unlink(missing_ok=True)

    srv = start_server(binary, port, threads, aof_path, "everysec")
    bench = None
    try:
        # 1. Seed deterministic canary keys
        with RespClient("127.0.0.1", port) as c:
            for i in range(200):
                assert c.cmd("SET", f"canary:perm:{i}", f"val_{i}") == "OK"
            for i in range(20):
                assert c.cmd("SET", f"canary:del:{i}", "temp") == "OK"
                assert c.cmd("DEL", f"canary:del:{i}") == 1
            for i in range(20):
                assert c.cmd("SET", f"canary:ttl:{i}", f"ttl_val_{i}", "EX", "600") == "OK"
            for i in range(20):
                assert c.cmd("SET", f"canary:exp:{i}", "short", "EX", "2") == "OK"

        # Wait >1s so background everysec flush writes canary batch to disk/page-cache
        time.sleep(1.3)

        # 2. Launch high-concurrency redis-benchmark SET traffic
        bench = subprocess.Popen(
            [
                "redis-benchmark",
                "-h", "127.0.0.1",
                "-p", str(port),
                "-c", "32",
                "-n", "500000",
                "-r", "5000",
                "-P", "8",
                "-t", "set",
                "-q",
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )

        # Let concurrent writes run briefly, then hard-kill the server mid-flight
        time.sleep(0.4)
        kill_server_hard(srv)
        print(f"  -> Sent SIGKILL to server pid={srv.pid} mid-benchmark.")
    finally:
        if bench is not None and bench.poll() is None:
            bench.terminate()
            try:
                bench.wait(timeout=3.0)
            except subprocess.TimeoutExpired:
                bench.kill()
                bench.wait()
        if srv.poll() is None:
            kill_server_hard(srv)

    # Wait for 2-second canary:exp:* keys to expire before recovery check
    time.sleep(1.5)

    assert aof_path.exists(), "AOF file does not exist after SIGKILL"
    raw_size = aof_path.stat().st_size
    gt_kv, gt_records, gt_valid_bytes = compute_aof_ground_truth(aof_path)
    print(
        f"  -> Post-SIGKILL AOF: file_size={raw_size} B, "
        f"valid_records={gt_records}, valid_bytes={gt_valid_bytes} B, unique_keys={len(gt_kv)}"
    )
    assert gt_records >= 260, f"Expected at least 260 flushed records, got {gt_records}"

    # 3. Restart server to recover AOF
    srv2 = start_server(binary, port, threads, aof_path, "everysec")
    try:
        with RespClient("127.0.0.1", port) as c:
            # Verify all canary permanent keys
            for i in range(200):
                got = c.cmd("GET", f"canary:perm:{i}")
                assert got == f"val_{i}", f"Mismatch on canary:perm:{i}: {got!r}"
            # Verify all deleted keys stay deleted
            for i in range(20):
                assert c.cmd("GET", f"canary:del:{i}") is None, f"Deleted key resurrected: {i}"
            # Verify long-TTL keys still alive and TTL strictly decreased (< 600)
            for i in range(20):
                assert c.cmd("GET", f"canary:ttl:{i}") == f"ttl_val_{i}"
                ttl = c.cmd("TTL", f"canary:ttl:{i}")
                assert 0 < ttl < 600, f"Unexpected TTL for canary:ttl:{i}: {ttl}"
            # Verify expired keys stay expired
            for i in range(20):
                assert c.cmd("GET", f"canary:exp:{i}") is None, f"Expired key resurrected: {i}"

            # Verify up to 500 keys written by redis-benchmark against AOF ground truth
            bench_keys = [k for k in gt_kv if not k.startswith("canary:")]
            sample = random.sample(bench_keys, min(500, len(bench_keys)))
            now_ms = int(time.time() * 1000)
            for k in sample:
                expected_val, exp_ms = gt_kv[k]
                got = c.cmd("GET", k)
                if exp_ms is not None and exp_ms <= now_ms:
                    assert got is None, f"Expired bench key {k} still alive"
                else:
                    assert got == expected_val, f"Bench key {k}: expected {expected_val!r}, got {got!r}"

            print(f"  -> Verified 260 canary keys + {len(sample)} benchmark keys: 100% EXACT MATCH.")

        out, _ = stop_server_gracefully(srv2)
        assert f"Successfully replayed {gt_records} records from AOF." in out, (
            f"Unexpected replay log:\n{out}"
        )
        size_after_restart = aof_path.stat().st_size
        assert size_after_restart == gt_valid_bytes, (
            f"AOF size changed after clean replay (expected {gt_valid_bytes}, got {size_after_restart})"
        )
        print(f"  -> Clean restart replay confirmed zero re-logging (size={size_after_restart} B).")
    finally:
        if srv2.poll() is None:
            kill_server_hard(srv2)

    return aof_path


def test_truncated_tail_tolerance(binary: str, port: int, threads: int, aof_path: Path) -> None:
    print("\n=== [Test 2] Truncated-tail tolerance (partial header & partial payload) ===")

    cases = [
        ("2-byte truncated length header", b"\x20\x00"),
        ("4-byte header (len=128) + 17-byte partial payload", struct.pack("<I", 128) + b"*3\r\n$3\r\nSET\r\n$3\r\n"),
    ]

    for idx, (label, garbage) in enumerate(cases, start=1):
        good_size = aof_path.stat().st_size
        with open(aof_path, "ab") as f:
            f.write(garbage)
        corrupted_size = aof_path.stat().st_size
        assert corrupted_size == good_size + len(garbage)

        srv = start_server(binary, port, threads, aof_path, "everysec")
        try:
            # 1. File must be ftruncate'd back to exact good_size
            truncated_size = aof_path.stat().st_size
            assert truncated_size == good_size, (
                f"[{label}] Expected file truncated to {good_size} B, got {truncated_size} B"
            )

            # 2. Historical data intact + new writes append cleanly after truncation
            new_key = f"after_trunc_{idx}"
            new_val = f"ok_{idx}"
            with RespClient("127.0.0.1", port) as c:
                assert c.cmd("GET", "canary:perm:0") == "val_0"
                assert c.cmd("GET", "canary:perm:199") == "val_199"
                assert c.cmd("SET", new_key, new_val) == "OK"

            stop_server_gracefully(srv)
        finally:
            if srv.poll() is None:
                kill_server_hard(srv)

        # 3. Restart again to confirm post-truncation append is valid and replayable
        srv_check = start_server(binary, port, threads, aof_path, "everysec")
        try:
            with RespClient("127.0.0.1", port) as c:
                assert c.cmd("GET", new_key) == new_val, f"Post-truncation key {new_key} lost"
            stop_server_gracefully(srv_check)
        finally:
            if srv_check.poll() is None:
                kill_server_hard(srv_check)

        print(f"  -> Case 2.{idx} ({label}): truncated {corrupted_size} -> {good_size} B & post-append verified.")


def test_repeated_sigkill_rounds(binary: str, port: int, threads: int, workdir: Path, rounds: int = 3) -> None:
    print(f"\n=== [Test 3] Repeated {rounds}-round SIGKILL stress loop ===")
    aof_path = workdir / "repeated_kill.aof"
    aof_path.unlink(missing_ok=True)

    for r in range(1, rounds + 1):
        srv = start_server(binary, port, threads, aof_path, "always")
        try:
            with RespClient("127.0.0.1", port) as c:
                for i in range(100):
                    assert c.cmd("SET", f"round:{r}:k:{i}", f"v_{r}_{i}") == "OK"
            # Hard-kill immediately after kAlways acknowledgments
            kill_server_hard(srv)
        finally:
            if srv.poll() is None:
                kill_server_hard(srv)

        # Restart and verify ALL rounds 1..r survived intact
        srv_verify = start_server(binary, port, threads, aof_path, "everysec")
        try:
            with RespClient("127.0.0.1", port) as c:
                for prev in range(1, r + 1):
                    for i in (0, 49, 99):
                        got = c.cmd("GET", f"round:{prev}:k:{i}")
                        assert got == f"v_{prev}_{i}", (
                            f"Round {r} verify failed on round:{prev}:k:{i}: got {got!r}"
                        )
            stop_server_gracefully(srv_verify)
        finally:
            if srv_verify.poll() is None:
                kill_server_hard(srv_verify)
        print(f"  -> Round {r}/{rounds} SIGKILL + full recovery passed.")


def main() -> int:
    parser = argparse.ArgumentParser(description="mini_kv_server SIGKILL crash-recovery test")
    parser.add_argument(
        "--binary",
        default="./build/release/mini_kv_server",
        help="Path to mini_kv_server binary (default: ./build/release/mini_kv_server)",
    )
    parser.add_argument("--port", type=int, default=16379, help="Test port (default: 16379)")
    parser.add_argument("--threads", type=int, default=4, help="Reactor threads (default: 4)")
    args = parser.parse_args()

    if not Path(args.binary).is_file():
        print(f"ERROR: binary not found: {args.binary}", file=sys.stderr)
        return 1

    # Put temporary AOF files under ./build (real ext4 disk, avoiding /tmp tmpfs)
    base_dir = Path("build")
    base_dir.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="crash_test_", dir=base_dir) as tmp:
        workdir = Path(tmp)
        aof_path = test_sigkill_mid_benchmark(args.binary, args.port, args.threads, workdir)
        test_truncated_tail_tolerance(args.binary, args.port, args.threads, aof_path)
        test_repeated_sigkill_rounds(args.binary, args.port, args.threads, workdir, rounds=3)

    print("\nALL CRASH-RECOVERY & TRUNCATED-TAIL TESTS PASSED.")
    return 0


if __name__ == "__main__":
    sys.exit(main())