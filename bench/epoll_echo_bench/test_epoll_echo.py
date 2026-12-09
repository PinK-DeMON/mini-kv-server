#!/usr/bin/env python3
import os
import signal
import socket
import struct
import subprocess
import sys
import threading
import time


def wait_port_ready(host: str, port: int, timeout: float = 3.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            with socket.create_connection((host, port), timeout=0.2):
                return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError(f"Server did not start listening on {host}:{port}")


def recv_exact(sock: socket.socket, n: int) -> bytes:
    chunks = []
    remaining = n
    while remaining > 0:
        data = sock.recv(remaining)
        if not data:
            raise RuntimeError(f"Unexpected EOF: missing {remaining}/{n} bytes")
        chunks.append(data)
        remaining -= len(data)
    return b"".join(chunks)


def get_open_fd_count(pid: int) -> int:
    return len(os.listdir(f"/proc/{pid}/fd"))


def test_multiclient_silent_isolation(port: int) -> None:
    """Client A stays silent; B and C exchange messages; then A sends and receives."""
    s_a = socket.create_connection(("127.0.0.1", port), timeout=3.0)
    s_b = socket.create_connection(("127.0.0.1", port), timeout=3.0)
    s_c = socket.create_connection(("127.0.0.1", port), timeout=3.0)
    try:
        for i in range(20):
            msg_b = f"from-B-{i}\n".encode()
            msg_c = f"from-C-{i}\n".encode()
            s_b.sendall(msg_b)
            s_c.sendall(msg_c)
            assert recv_exact(s_b, len(msg_b)) == msg_b
            assert recv_exact(s_c, len(msg_c)) == msg_c

        msg_a = b"client-A-wakes-up\n"
        s_a.sendall(msg_a)
        assert recv_exact(s_a, len(msg_a)) == msg_a
    finally:
        s_a.close()
        s_b.close()
        s_c.close()


def test_burst_accept(port: int, count: int = 24) -> None:
    """Spawn many concurrent connections simultaneously (critical for ET accept loop)."""
    barrier = threading.Barrier(count)
    errors = []

    def worker(idx: int) -> None:
        try:
            barrier.wait()
            with socket.create_connection(("127.0.0.1", port), timeout=5.0) as s:
                payload = f"burst-client-{idx}-payload\n".encode()
                s.sendall(payload)
                got = recv_exact(s, len(payload))
                if got != payload:
                    errors.append(f"client {idx}: mismatch")
        except Exception as exc:
            errors.append(f"client {idx}: {exc}")

    threads = [threading.Thread(target=worker, args=(i,)) for i in range(count)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()

    if errors:
        raise AssertionError(f"Burst accept failed: {errors[:3]}")


def test_large_binary_echo(port: int, size: int = 65536) -> None:
    """Send 64KB random binary data (incl. \\0 and \\r\\n) and verify exact echo."""
    payload = os.urandom(size)
    send_err = []

    with socket.create_connection(("127.0.0.1", port), timeout=5.0) as s:
        s.settimeout(5.0)

        def sender() -> None:
            try:
                s.sendall(payload)
            except Exception as exc:
                send_err.append(exc)

        t = threading.Thread(target=sender)
        t.start()
        got = recv_exact(s, size)
        t.join()

        if send_err:
            raise send_err[0]
        assert got == payload, "64KB binary echo mismatch"


def test_rst_and_fd_leak(port: int, pid: int, baseline_fds: int) -> None:
    """Force TCP RST on client A (SIGPIPE defense) and verify server survives with no fd leak."""
    for _ in range(5):
        s_rst = socket.create_connection(("127.0.0.1", port), timeout=3.0)
        # SO_LINGER(on=1, linger=0) triggers immediate TCP RST on close()
        s_rst.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        s_rst.sendall(b"trigger-rst" * 100)
        s_rst.close()

    # Verify server is still alive and responsive
    with socket.create_connection(("127.0.0.1", port), timeout=3.0) as s_ok:
        msg = b"still-alive-after-rst\n"
        s_ok.sendall(msg)
        assert recv_exact(s_ok, len(msg)) == msg

    # Wait briefly for EOF cleanup and verify fd count returns to baseline
    time.sleep(0.15)
    after_fds = get_open_fd_count(pid)
    assert after_fds <= baseline_fds, (
        f"Possible fd leak: baseline={baseline_fds}, after={after_fds}"
    )


def run_suite(binary: str, port: int, is_et: int) -> None:
    mode_name = "ET" if is_et else "LT"
    print(f"\n=== Running Functional Suite [{mode_name} mode] ===")
    proc = subprocess.Popen(
        [binary, str(port), str(is_et)],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        wait_port_ready("127.0.0.1", port)
        time.sleep(0.1)
        baseline_fds = get_open_fd_count(proc.pid)

        tests = [
            ("MultiClientSilentIsolation", lambda: test_multiclient_silent_isolation(port)),
            ("BurstAccept24", lambda: test_burst_accept(port, 24)),
            ("LargeBinaryEcho64KB", lambda: test_large_binary_echo(port, 65536)),
            ("RstSurvivalAndNoFdLeak", lambda: test_rst_and_fd_leak(port, proc.pid, baseline_fds)),
        ]
        for name, fn in tests:
            fn()
            print(f"  [PASS] {name}")

        assert proc.poll() is None, "Server exited unexpectedly during tests"
    finally:
        proc.send_signal(signal.SIGINT)
        try:
            _, stderr_out = proc.communicate(timeout=3.0)
        except subprocess.TimeoutExpired:
            proc.kill()
            _, stderr_out = proc.communicate()

        if "AddressSanitizer" in stderr_out or "LeakSanitizer" in stderr_out:
            print(stderr_out, file=sys.stderr)
            raise AssertionError(f"Sanitizer error detected in {mode_name} mode!")


def main() -> None:
    if len(sys.argv) < 2:
        print(f"Usage: {sys.argv[0]} <path-to-epoll_echo_server> [base_port]")
        sys.exit(1)

    binary = sys.argv[1]
    base_port = int(sys.argv[2]) if len(sys.argv) > 2 else 18888

    run_suite(binary, base_port, 0)
    run_suite(binary, base_port + 1, 1)
    print("\nAll LT & ET functional tests passed.")


if __name__ == "__main__":
    main()