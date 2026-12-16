#!/usr/bin/env bash
set -euo pipefail

BIN="${BIN:-./build/release/mini_kv_server}"
PORT="${PORT:-16379}"
RUNS="${RUNS:-3}"          # 每组运行次数，默认 3 次取中位数（试跑可设 RUNS=1）
DATA_SIZE="${DATA_SIZE:-64}"
KEY_SPACE="${KEY_SPACE:-50000}"

OUT_DIR="bench/results/e2e_bench"
CSV_FILE="${OUT_DIR}/summary.csv"
AOF_TMP="./build/e2e_bench_tmp.aof"
SRV_PID=""

if [[ ! -x "${BIN}" ]]; then
    echo "ERROR: server binary not found or not executable: ${BIN}" >&2
    echo "Build first: cmake --preset release && cmake --build --preset release --target mini_kv_server -j\$(nproc)" >&2
    exit 1
fi

mkdir -p "${OUT_DIR}" ./build

cleanup() {
    if [[ -n "${SRV_PID}" ]] && kill -0 "${SRV_PID}" 2>/dev/null; then
        kill -INT "${SRV_PID}" 2>/dev/null || true
        wait "${SRV_PID}" 2>/dev/null || true
    fi
    rm -f "${AOF_TMP}"
}
trap cleanup EXIT INT TERM

stop_server() {
    if [[ -n "${SRV_PID}" ]] && kill -0 "${SRV_PID}" 2>/dev/null; then
        kill -INT "${SRV_PID}" 2>/dev/null || true
        wait "${SRV_PID}" 2>/dev/null || true
    fi
    SRV_PID=""
}

start_server() {
    local threads="$1"
    local cpu_mask="$2"
    local aof_mode="$3"   # off | everysec

    stop_server
    rm -f "${AOF_TMP}"

    local cmd=("${BIN}" "--port" "${PORT}" "--threads" "${threads}" "--idle-timeout" "0")
    if [[ "${aof_mode}" != "off" ]]; then
        cmd+=("--aof" "${AOF_TMP}" "--fsync" "${aof_mode}")
    fi

    if [[ -n "${cpu_mask}" ]]; then
        taskset -c "${cpu_mask}" "${cmd[@]}" >/dev/null 2>&1 &
    else
        "${cmd[@]}" >/dev/null 2>&1 &
    fi
    SRV_PID=$!

    # 等待端口就绪
    for _ in $(seq 1 100); do
        if ! kill -0 "${SRV_PID}" 2>/dev/null; then
            echo "ERROR: server exited prematurely!" >&2
            exit 1
        fi
        if redis-cli -p "${PORT}" PING 2>/dev/null | grep -q "PONG"; then
            # 预热：填充 50,000 Key 空间并预热内存页与缓存
            taskset -c 2,3 redis-benchmark -p "${PORT}" --threads 2 \
                -c 16 -n "${KEY_SPACE}" -P 16 -r "${KEY_SPACE}" -d "${DATA_SIZE}" \
                -t set -q >/dev/null 2>&1
            return 0
        fi
        sleep 0.05
    done
    echo "ERROR: timed out waiting for server on port ${PORT}" >&2
    exit 1
}

# 运行单组测试 RUNS 次并取中位数，写入 CSV + 打印一行摘要
run_case() {
    local matrix="$1"
    local srv_threads="$2"
    local srv_cpus="$3"
    local cli_cpus="$4"
    local aof_mode="$5"
    local clients="$6"
    local pipeline="$7"
    local requests="$8"
    local op="$9"            # set | get

    local cli_threads=2
    if (( clients < 2 )); then
        cli_threads=1
    fi

    local tmp_dir
    tmp_dir=$(mktemp -d)
    local run_idx
    for run_idx in $(seq 1 "${RUNS}"); do
        local out_file="${tmp_dir}/run_${run_idx}.txt"
        local bench_cmd=(
            redis-benchmark -h 127.0.0.1 -p "${PORT}"
            --threads "${cli_threads}"
            -c "${clients}" -n "${requests}" -P "${pipeline}"
            -r "${KEY_SPACE}" -d "${DATA_SIZE}" -t "${op}"
        )
        if [[ -n "${cli_cpus}" ]]; then
            taskset -c "${cli_cpus}" "${bench_cmd[@]}" >"${out_file}" 2>/dev/null
        else
            "${bench_cmd[@]}" >"${out_file}" 2>/dev/null
        fi
    done

    # 用 Python 解析 redis-benchmark 8.x 输出并取中位数
    local parsed
    parsed=$(python3 - "${tmp_dir}" "${RUNS}" <<'PYEOF'
import pathlib, re, statistics, sys

tmp_dir = pathlib.Path(sys.argv[1])
runs = int(sys.argv[2])

qps_l, avg_l, p50_l, p99_l, p999_l, max_l = [], [], [], [], [], []

for i in range(1, runs + 1):
    text = (tmp_dir / f"run_{i}.txt").read_text(encoding="utf-8", errors="replace")

    m_qps = re.search(r"throughput summary:\s*([0-9.]+)\s+requests per second", text)
    m_lat = re.search(
        r"avg\s+min\s+p50\s+p95\s+p99\s+max\s*\n\s*([0-9.]+)\s+([0-9.]+)\s+([0-9.]+)\s+([0-9.]+)\s+([0-9.]+)\s+([0-9.]+)",
        text,
    )
    if not m_qps or not m_lat:
        raise SystemExit(f"Failed to parse benchmark output:\n{text[:600]}")

    qps_l.append(float(m_qps.group(1)))
    avg_l.append(float(m_lat.group(1)))
    p50_l.append(float(m_lat.group(3)))
    p99_l.append(float(m_lat.group(5)))
    max_l.append(float(m_lat.group(6)))

    # 从 percentile distribution 找第一个 >= 99.900% 的行作为 P99.9
    p999_val = float(m_lat.group(6))
    for pm in re.finditer(r"([0-9.]+)%\s*<=\s*([0-9.]+)\s+milliseconds", text):
        if float(pm.group(1)) >= 99.900:
            p999_val = float(pm.group(2))
            break
    p999_l.append(p999_val)

print(
    f"{statistics.median(qps_l):.2f},"
    f"{statistics.median(avg_l):.3f},"
    f"{statistics.median(p50_l):.3f},"
    f"{statistics.median(p99_l):.3f},"
    f"{statistics.median(p999_l):.3f},"
    f"{statistics.median(max_l):.3f}"
)
PYEOF
    )
    rm -rf "${tmp_dir}"

    IFS=',' read -r qps avg p50 p99 p999 max_lat <<< "${parsed}"
    echo "${matrix},${srv_threads},${srv_cpus:-shared},${cli_threads},${cli_cpus:-shared},${aof_mode},${clients},${pipeline},${requests},${DATA_SIZE},${KEY_SPACE},${op^^},${qps},${avg},${p50},${p99},${p999},${max_lat}" >> "${CSV_FILE}"

    printf "%-10s | T=%-1s | AOF=%-8s | c=%-3s | P=%-2s | %-3s | QPS=%10s | P50=%6s ms | P99=%6s ms | P99.9=%6s ms\n" \
        "${matrix}" "${srv_threads}" "${aof_mode}" "${clients}" "${pipeline}" "${op^^}" "${qps}" "${p50}" "${p99}" "${p999}"
}

echo "matrix,srv_threads,srv_cpus,cli_threads,cli_cpus,aof,clients,pipeline,requests,data_bytes,key_space,op,qps,avg_ms,p50_ms,p99_ms,p999_ms,max_ms" > "${CSV_FILE}"

echo "=============================================================================================================="
echo "mini_kv_server End-to-End Gradient Benchmark (runs=${RUNS} median, -d ${DATA_SIZE}B, -r ${KEY_SPACE})"
echo "=============================================================================================================="

# Matrix A: 并发连接 x Pipeline 梯度（2T 服务端核 0,1 vs 压测端核 2,3）
echo ""
echo "[Matrix A] Concurrency (1/16/64/256) x Pipeline (1/16) | Server: 2T on CPU 0,1 | Client: CPU 2,3"
start_server 2 "0,1" "off"
for pipeline in 1 16; do
    for clients in 1 16 64 256; do
        reqs=100000
        if (( pipeline == 1 && clients == 1 )); then
            reqs=50000
        elif (( pipeline == 16 )); then
            reqs=200000
        fi
        run_case "matrix_a" 2 "0,1" "2,3" "off" "${clients}" "${pipeline}" "${reqs}" "set"
        run_case "matrix_a" 2 "0,1" "2,3" "off" "${clients}" "${pipeline}" "${reqs}" "get"
    done
done

# Matrix B: 服务端线程数扩展曲线（1T vs 2T vs 4T，固定 c=64）
echo ""
echo "[Matrix B] Server Thread Scaling (1T / 2T / 4T) | c=64, P=1 & P=16"
for srv_t in 1 2 4; do
    if (( srv_t == 1 )); then
        srv_mask="0"
        cli_mask="2,3"
    elif (( srv_t == 2 )); then
        srv_mask="0,1"
        cli_mask="2,3"
    else
        # 4 vCPU 环境下 4T 服务端占满全部 4 核，压测端同机共享（标注 oversubscription）
        srv_mask="0-3"
        cli_mask=""
    fi
    start_server "${srv_t}" "${srv_mask}" "off"
    run_case "matrix_b" "${srv_t}" "${srv_mask}" "${cli_mask}" "off" 64 1  100000 "set"
    run_case "matrix_b" "${srv_t}" "${srv_mask}" "${cli_mask}" "off" 64 1  100000 "get"
    run_case "matrix_b" "${srv_t}" "${srv_mask}" "${cli_mask}" "off" 64 16 200000 "set"
    run_case "matrix_b" "${srv_t}" "${srv_mask}" "${cli_mask}" "off" 64 16 200000 "get"
done

# Matrix C: 隔离核下 AOF OFF vs AOF ON (everysec) 对比（2T 服务端）
echo ""
echo "[Matrix C] Isolated-Core AOF Cost (2T on CPU 0,1 vs Client on CPU 2,3 | c=64, P=16)"
start_server 2 "0,1" "everysec"
run_case "matrix_c" 2 "0,1" "2,3" "everysec" 64 1  100000 "set"
run_case "matrix_c" 2 "0,1" "2,3" "everysec" 64 16 200000 "set"

stop_server
echo ""
echo "Done! Raw CSV saved to: ${CSV_FILE}"