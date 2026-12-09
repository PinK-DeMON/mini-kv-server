#!/usr/bin/env python3
import os
import shutil
import signal
import socket
import statistics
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


def run_strace_exp(binary: str, port: int, is_et: int, payload_bytes: int, rounds: int) -> None:
    """Exp 1: Count epoll_wait/read/write syscalls via strace -c."""
    mode_name = "ET (drain to EAGAIN)" if is_et else "LT (4KB per event)"
    print(f"\n--- Exp 1: strace -c [{mode_name}, {rounds} x {payload_bytes // 1024}KB] ---")

    cmd = [
        "strace",
        "-c",
        "-e",
        "trace=epoll_wait,epoll_pwait,read,write,accept4,epoll_ctl",
        binary,
        str(port),
        str(is_et),
    ]
    proc = subprocess.Popen(
        cmd,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        text=True,
        start_new_session=True,
    )
    try:
        wait_port_ready("127.0.0.1", port)
        # Wait a moment so the readiness-probe connection is cleaned up before payload
        time.sleep(0.1)

        payload = b"A" * payload_bytes
        with socket.create_connection(("127.0.0.1", port), timeout=5.0) as s:
            s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            for _ in range(rounds):
                send_err = []

                def sender() -> None:
                    try:
                        s.sendall(payload)
                    except Exception as exc:
                        send_err.append(exc)

                t = threading.Thread(target=sender)
                t.start()
                got = recv_exact(s, payload_bytes)
                t.join()
                if send_err:
                    raise send_err[0]
                assert len(got) == payload_bytes
        time.sleep(0.1)
    finally:
        os.killpg(proc.pid, signal.SIGINT)
        try:
            _, stderr_out = proc.communicate(timeout=5.0)
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, signal.SIGKILL)
            _, stderr_out = proc.communicate()

    print(stderr_out.strip())


def run_throughput_case(
    binary: str,
    port: int,
    is_et: int,
    clients: int,
    reqs_per_client: int,
    payload_bytes: int,
) -> tuple[float, float, float, float, float]:
    """Exp 2: Measure QPS, MB/s, Avg/P50/P99 RTT without strace overhead."""
    proc = subprocess.Popen(
        [binary, str(port), str(is_et)],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    try:
        wait_port_ready("127.0.0.1", port)
        payload = b"X" * payload_bytes
        barrier = threading.Barrier(clients)
        latencies_us: list[list[float]] = [[] for _ in range(clients)]
        errors = []

        def worker(idx: int) -> None:
            try:
                with socket.create_connection(("127.0.0.1", port), timeout=5.0) as s:
                    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                    # Warmup
                    s.sendall(payload)
                    recv_exact(s, payload_bytes)

                    local_lat = []
                    barrier.wait()
                    for _ in range(reqs_per_client):
                        t0 = time.perf_counter_ns()
                        s.sendall(payload)
                        recv_exact(s, payload_bytes)
                        t1 = time.perf_counter_ns()
                        local_lat.append((t1 - t0) / 1000.0)
                    latencies_us[idx] = local_lat
            except Exception as exc:
                errors.append(exc)

        threads = [threading.Thread(target=worker, args=(i,)) for i in range(clients)]
        t_start = time.perf_counter()
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        elapsed = time.perf_counter() - t_start

        if errors:
            raise errors[0]

        all_lat = [x for sub in latencies_us for x in sub]
        all_lat.sort()
        total_ops = len(all_lat)
        qps = total_ops / elapsed
        mb_s = (total_ops * payload_bytes) / (1024.0 * 1024.0) / elapsed
        avg_us = statistics.mean(all_lat)
        p50_us = all_lat[int(total_ops * 0.50)]
        p99_us = all_lat[min(total_ops - 1, int(total_ops * 0.99))]
        return qps, mb_s, avg_us, p50_us, p99_us
    finally:
        proc.send_signal(signal.SIGINT)
        try:
            proc.wait(timeout=3.0)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()


def main() -> None:
    if len(sys.argv) < 2:
        print(f"Usage: {sys.argv[0]} <path-to-release-epoll_echo_server> [base_port]")
        sys.exit(1)

    binary = sys.argv[1]
    base_port = int(sys.argv[2]) if len(sys.argv) > 2 else 19888

    if shutil.which("strace") is None:
        print("Error: 'strace' not found. Install it via: sudo apt install strace", file=sys.stderr)
        sys.exit(1)

    print("=========================================================================")
    print("Exp 1: LT vs ET Syscall Counts (64KB payload)")
    print("Note: Includes 1 probe conn + 1 test conn; std::cout/cerr adds ~4 write()")
    print("=========================================================================")
    run_strace_exp(binary, base_port, is_et=0, payload_bytes=65536, rounds=1)
    run_strace_exp(binary, base_port + 1, is_et=1, payload_bytes=65536, rounds=1)

    # Also test 10 x 64KB to amplify the ratio and dilute connection setup noise
    run_strace_exp(binary, base_port + 2, is_et=0, payload_bytes=65536, rounds=10)
    run_strace_exp(binary, base_port + 3, is_et=1, payload_bytes=65536, rounds=10)

    print("\n=========================================================================")
    print("Exp 2: Echo Throughput & RTT Latency (Release build, no strace)")
    print("=========================================================================")
    header = (
        f"{'Case':<28} {'QPS(ops/s)':>12} {'MB/s':>10} "
        f"{'Avg(us)':>10} {'P50(us)':>10} {'P99(us)':>10}"
    )
    print(header)
    print("-" * len(header))

    cases = [
        ("LT  1c  64B   (10k ops)", 0, 1, 10000, 64),
        ("ET  1c  64B   (10k ops)", 1, 1, 10000, 64),
        ("LT  1c  64KB  (500 ops)", 0, 1, 500, 65536),
        ("ET  1c  64KB  (500 ops)", 1, 1, 500, 65536),
        ("LT 16c  64B  (16k ops)", 0, 16, 1000, 64),
        ("ET 16c  64B  (16k ops)", 1, 16, 1000, 64),
        ("LT 16c  64KB (1.6k ops)", 0, 16, 100, 65536),
        ("ET 16c  64KB (1.6k ops)", 1, 16, 100, 65536),
    ]
    for idx, (label, is_et, clients, reqs, size) in enumerate(cases):
        qps, mb_s, avg_us, p50_us, p99_us = run_throughput_case(
            binary, base_port + 10 + idx, is_et, clients, reqs, size
        )
        print(
            f"{label:<28} {qps:>12.0f} {mb_s:>10.2f} "
            f"{avg_us:>10.2f} {p50_us:>10.2f} {p99_us:>10.2f}"
        )


if __name__ == "__main__":
    main()