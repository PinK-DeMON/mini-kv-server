#!/usr/bin/env python3
import socket
import statistics
import sys
import time


def recv_exact(sock: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise RuntimeError("Unexpected EOF")
        buf.extend(chunk)
    return bytes(buf)


def measure_ping_pong(host: str, port: int, nodelay: int, ops: int = 2000) -> list[float]:
    req = b"*1\r\n$4\r\nPING\r\n"
    expected = b"+PONG\r\n"
    lat_ms = []
    with socket.create_connection((host, port), timeout=5.0) as s:
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, nodelay)
        # Warmup
        for _ in range(20):
            s.sendall(req)
            assert recv_exact(s, len(expected)) == expected
        for _ in range(ops):
            t0 = time.perf_counter_ns()
            s.sendall(req)
            assert recv_exact(s, len(expected)) == expected
            t1 = time.perf_counter_ns()
            lat_ms.append((t1 - t0) / 1e6)
    return lat_ms


def measure_write_write_read(host: str, port: int, nodelay: int, ops: int = 40) -> list[float]:
    """Split a tiny PING into 2 small sends (write-write-read) to trigger Nagle + Delayed ACK."""
    part1 = b"*1\r\n"
    part2 = b"$4\r\nPING\r\n"
    expected = b"+PONG\r\n"
    lat_ms = []
    with socket.create_connection((host, port), timeout=5.0) as s:
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, nodelay)
        # Warmup
        s.sendall(part1 + part2)
        assert recv_exact(s, len(expected)) == expected
        for _ in range(ops):
            t0 = time.perf_counter_ns()
            s.sendall(part1)
            s.sendall(part2)
            assert recv_exact(s, len(expected)) == expected
            t1 = time.perf_counter_ns()
            lat_ms.append((t1 - t0) / 1e6)
    return lat_ms


def print_row(label: str, data: list[float]) -> None:
    data.sort()
    n = len(data)
    avg = statistics.mean(data)
    p50 = data[int(n * 0.50)]
    p99 = data[min(n - 1, int(n * 0.99))]
    mx = data[-1]
    print(f"{label:<36} | {avg:>9.3f} | {p50:>9.3f} | {p99:>9.3f} | {mx:>9.3f}")


def main() -> None:
    host = "127.0.0.1"
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 6379

    print(f"Target: {host}:{port}")
    print(f"{'Case':<36} | {'Avg(ms)':>9} | {'P50(ms)':>9} | {'P99(ms)':>9} | {'Max(ms)':>9}")
    print("-" * 86)

    print_row("1. Single-send PING (NODELAY=1)", measure_ping_pong(host, port, nodelay=1))
    print_row("2. Single-send PING (NODELAY=0)", measure_ping_pong(host, port, nodelay=0))
    print_row("3. Write-Write-Read (NODELAY=1)", measure_write_write_read(host, port, nodelay=1))
    print_row("4. Write-Write-Read (NODELAY=0)", measure_write_write_read(host, port, nodelay=0))


if __name__ == "__main__":
    main()