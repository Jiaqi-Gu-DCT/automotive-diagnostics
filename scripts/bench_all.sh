#!/usr/bin/env bash
# 三组核心量化数据一键压测：
#   A. UDS 端到端延迟：TCP 直连 / DoIP->ECU-A / DoIP->ISO-TP->ECU-B，1/10/50 并发
#   B. 固件下载三路径对比：同一 256KiB 固件，三条路径各 3 次取中位数
#   C. 断点续传恢复：60% 处 kill ECU -> 重启 -> 计时恢复窗口 + 跳过重传比例
# 输出: runtime/bench/*.csv 与汇总打印
set -euo pipefail

cd "$(dirname "$0")/.."
ROOT=$PWD
BENCH=runtime/bench
mkdir -p "$BENCH"

M2_PORT=13500       # bench 专用 TCP 直连 ECU 端口
GW_PORT=13501       # bench 专用网关端口
FW="$BENCH/firmware-256k.bin"
FW_SIZE=$((256 * 1024))
BLOCK=256
TOTAL_BLOCKS=$((FW_SIZE / BLOCK))          # 1024
STOP_AT=$((TOTAL_BLOCKS * 60 / 100))       # 60% 处暂停 = 614 块

LAT_CSV="$BENCH/latency.csv"
DL_CSV="$BENCH/download.csv"
RS_CSV="$BENCH/resume.csv"

PIDS=()
cleanup() { for p in "${PIDS[@]:-}"; do kill "$p" 2>/dev/null || true; done; }
trap cleanup EXIT

need() { [[ -x "build/$1" ]] || { echo "缺少 build/$1，请先 cmake --build build -j4" >&2; exit 1; }; }
for exe in m2_ecu m4_gateway m4_can_ecu bench_uds_latency bench_download; do need "$exe"; done

if ! ip link show dev vcan0 >/dev/null 2>&1; then
    echo "vcan0 不存在，执行 setup_vcan.sh"
    sudo ./scripts/setup_vcan.sh
fi

# ---- 生成 256KiB 伪随机固件（内容确定性，便于 CRC 验证）----
python3 - <<PY
from pathlib import Path
Path("$FW").write_bytes(bytes((i * 37 + 11) & 0xff for i in range($FW_SIZE)))
PY

# ---- bench 专用配置：放宽连接数上限到 64 ----
cat > "$BENCH/m2_bench.ini" <<EOF
[network]
bind_ip = 127.0.0.1
port = $M2_PORT
max_connections = 64

[session]
s3_timeout_ms = 5000
p2_ms = 50
p2_star_ms = 5000

[security]
max_attempts = 3
lockout_ms = 10000

[storage]
data_dir = $BENCH/ecu0

[flash]
base_address = 65536
capacity = 1048576
max_block_length = 256

[identity]
vin = LSVAU2180N2000000
software_version = 4.0.0-BENCH

[demo]
seed_dtcs = true
EOF

cat > "$BENCH/gateway.ini" <<EOF
[network]
bind_ip = 127.0.0.1
port = $GW_PORT
max_connections = 64
[doip]
gateway_address = 0
ethernet_target = 1
can_target = 2
tester_address = 3712
tester_address_end = 4096
inactivity_timeout_ms = 30000
alive_response_timeout_ms = 2000
[can]
interface = vcan0
request_id = 2016
response_id = 2024
[isotp]
block_size = 3
stmin = 1
fc_timeout_ms = 1000
cf_timeout_ms = 1000
[timeouts]
can_response_ms = 1500
can_extended_response_ms = 6000
[session]
s3_timeout_ms = 5000
p2_ms = 50
p2_star_ms = 5000
[security]
max_attempts = 3
lockout_ms = 10000
[storage]
data_dir = $BENCH/ecu_a
[flash]
base_address = 65536
capacity = 1048576
max_block_length = 256
[identity]
vin = LSVAU2180N2000001
software_version = 4.0.0-ECU-A
[demo]
seed_dtcs = true
EOF

cat > "$BENCH/can_ecu.ini" <<EOF
[can]
interface = vcan0
request_id = 2016
response_id = 2024
[isotp]
block_size = 3
stmin = 1
fc_timeout_ms = 1000
cf_timeout_ms = 1000
[session]
s3_timeout_ms = 5000
p2_ms = 50
p2_star_ms = 5000
[security]
max_attempts = 3
lockout_ms = 10000
[storage]
data_dir = $BENCH/ecu_b
[flash]
base_address = 65536
capacity = 1048576
max_block_length = 256
[identity]
vin = LSVAU2180N2000002
software_version = 4.0.0-ECU-B
[demo]
seed_dtcs = true
EOF

start_m2()  { ./build/m2_ecu "$BENCH/m2_bench.ini"  > "$BENCH/m2.log" 2>&1 & PIDS+=($!); sleep 1; }
stop_all()  { cleanup; PIDS=(); sleep 1; }
start_m4()  {
    ./build/m4_can_ecu "$BENCH/can_ecu.ini"  > "$BENCH/can_ecu.log" 2>&1 & PIDS+=($!)
    ./build/m4_gateway "$BENCH/gateway.ini" > "$BENCH/gateway.log" 2>&1 & PIDS+=($!)
    sleep 1
}

echo "mode,target,clients,req_per_client,ok,nrc,transport_errors,min_us,avg_us,p50_us,p95_us,p99_us,max_us,wall_ms,throughput_rps" > "$LAT_CSV"
echo "path,run,bytes,resume_offset,blocks,prep_ms,transfer_ms,total_ms,throughput_kbs,result" > "$DL_CSV"
echo "stop_offset,total_bytes,avoided_pct,recovery_ms,resume_transfer_ms,result" > "$RS_CSV"

# ============ A. UDS 端到端延迟 ============
echo "===== A1. TCP 直连延迟 ====="
start_m2
for spec in "1 200" "10 100" "50 40"; do
    set -- $spec
    ./build/bench_uds_latency tcp 127.0.0.1 $M2_PORT "$1" "$2" "$LAT_CSV" || true
done
stop_all

echo "===== A2. DoIP -> ECU-A 延迟 ====="
start_m4
for spec in "1 200" "10 100" "50 40"; do
    set -- $spec
    ./build/bench_uds_latency doip 127.0.0.1 $GW_PORT "$1" "$2" 0001 "$LAT_CSV" || true
done

echo "===== A3. DoIP -> ISO-TP -> ECU-B 延迟 ====="
for spec in "1 200" "10 50"; do
    set -- $spec
    ./build/bench_uds_latency doip 127.0.0.1 $GW_PORT "$1" "$2" 0002 "$LAT_CSV" || true
done
stop_all

# ============ B. 固件下载三路径对比 ============
echo "===== B1. TCP 直连下载 x3 ====="
start_m2
for run in 1 2 3; do
    ./build/bench_download tcp 127.0.0.1 $M2_PORT - "$FW" 00010000 \
        | grep BENCH_DOWNLOAD \
        | sed -E 's/BENCH_DOWNLOAD path=([^ ]+) bytes=([0-9]+) resume_offset=([0-9]+) blocks=([0-9]+) prep_ms=([0-9.]+) transfer_ms=([0-9.]+) total_ms=([0-9.]+) throughput_kbs=([0-9.]+) result=(.+)/\1,'"$run"',\2,\3,\4,\5,\6,\7,\8,\9/' >> "$DL_CSV" || true
done
stop_all

echo "===== B2/B3. DoIP 直达 ECU-A 与 DoIP->ISO-TP->ECU-B 各 x3 ====="
start_m4
for target in 0001 0002; do
    for run in 1 2 3; do
        ./build/bench_download doip 127.0.0.1 $GW_PORT "$target" "$FW" 00010000 \
            | grep BENCH_DOWNLOAD \
            | sed -E 's/BENCH_DOWNLOAD path=([^ ]+) bytes=([0-9]+) resume_offset=([0-9]+) blocks=([0-9]+) prep_ms=([0-9.]+) transfer_ms=([0-9.]+) total_ms=([0-9.]+) throughput_kbs=([0-9.]+) result=(.+)/\1,'"$run"',\2,\3,\4,\5,\6,\7,\8,\9/' >> "$DL_CSV"
    done
done

# ============ C. 断点续传恢复 ============
echo "===== C. 60% 处中断 -> ECU 重启 -> 续传恢复计时 ====="
# 清掉 ECU-B 的刷写状态，保证从 0 开始
rm -rf "$BENCH/ecu_b"
OUT1=$(./build/bench_download doip 127.0.0.1 $GW_PORT 0002 "$FW" 00010000 stop-after=$STOP_AT)
echo "$OUT1" | grep BENCH_DOWNLOAD
STOP_OFFSET=$(echo "$OUT1" | sed -E 's/.*resume_offset=([0-9]+).*/\1/')

# 杀掉 CAN 侧 ECU，模拟刷写中途 ECU 崩溃
CAN_PID=${PIDS[0]}
kill "$CAN_PID" 2>/dev/null || true
wait "$CAN_PID" 2>/dev/null || true
sleep 1

# T0: 重启 ECU 的时刻
T0=$(date +%s%3N)
./build/m4_can_ecu "$BENCH/can_ecu.ini" > "$BENCH/can_ecu_restart.log" 2>&1 & PIDS+=($!)
sleep 1
OUT2=$(./build/bench_download doip 127.0.0.1 $GW_PORT 0002 "$FW" 00010000)
T1=$(date +%s%3N)
echo "$OUT2" | grep BENCH_DOWNLOAD

RECOVERY_MS=$((T1 - T0))
RESUME_OFFSET=$(echo "$OUT2" | sed -E 's/.*resume_offset=([0-9]+).*/\1/')
RESUME_MS=$(echo "$OUT2" | sed -E 's/.*transfer_ms=([0-9.]+).*/\1/')
AVOIDED=$(python3 -c "print(f'{$RESUME_OFFSET / $FW_SIZE * 100:.1f}')")
RESULT=$(echo "$OUT2" | grep -q 'result=OK' && echo OK || echo FAIL)
echo "$STOP_OFFSET,$FW_SIZE,$AVOIDED,$RECOVERY_MS,$RESUME_MS,$RESULT" >> "$RS_CSV"

stop_all

echo
echo "================= 汇总 ================="
echo "--- 延迟 (latency.csv) ---"; column -s, -t "$LAT_CSV" 2>/dev/null || cat "$LAT_CSV"
echo "--- 下载 (download.csv) ---"; column -s, -t "$DL_CSV" 2>/dev/null || cat "$DL_CSV"
echo "--- 续传 (resume.csv) ---"; column -s, -t "$RS_CSV" 2>/dev/null || cat "$RS_CSV"
echo "BENCH_ALL=DONE"
