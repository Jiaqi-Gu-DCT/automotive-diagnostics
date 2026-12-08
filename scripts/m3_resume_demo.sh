#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."
ROOT=$PWD
DEMO_DIR=runtime/m3-demo
PORT=13402
GATEWAY_PID=
ECU_PID=

cleanup() {
    if [[ -n "$ECU_PID" ]]; then kill "$ECU_PID" 2>/dev/null || true; fi
    if [[ -n "$GATEWAY_PID" ]]; then kill "$GATEWAY_PID" 2>/dev/null || true; fi
}
trap cleanup EXIT

if ! ip link show dev vcan0 >/dev/null 2>&1; then
    printf 'vcan0 不存在，请先执行 ./scripts/setup_vcan.sh\n' >&2
    exit 1
fi
for executable in m4_can_ecu m4_gateway m4_tester; do
    if [[ ! -x "build/$executable" ]]; then
        printf '缺少 build/%s，请先执行 cmake --build build -j2\n' "$executable" >&2
        exit 1
    fi
done

rm -rf "$DEMO_DIR"
mkdir -p "$DEMO_DIR"
python3 - <<'PY'
from pathlib import Path
Path('runtime/m3-demo/firmware-v1.bin').write_bytes(
    bytes((i * 37 + 11) & 0xff for i in range(900))
)
PY

cat > "$DEMO_DIR/gateway.ini" <<EOF
[network]
bind_ip = 127.0.0.1
port = $PORT
max_connections = 8
[doip]
gateway_address = 0
ethernet_target = 1
can_target = 2
tester_address = 3712
inactivity_timeout_ms = 5000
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
data_dir = $DEMO_DIR/ecu_a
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

cat > "$DEMO_DIR/can_ecu.ini" <<EOF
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
data_dir = $DEMO_DIR/ecu_b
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

./build/m4_can_ecu "$DEMO_DIR/can_ecu.ini" > "$DEMO_DIR/ecu.log" 2>&1 &
ECU_PID=$!
./build/m4_gateway "$DEMO_DIR/gateway.ini" > "$DEMO_DIR/gateway.log" 2>&1 &
GATEWAY_PID=$!
sleep 1
kill -0 "$ECU_PID"
kill -0 "$GATEWAY_PID"

./build/m4_tester 127.0.0.1 "$PORT" 0002 \
    'session extended' unlock 'session programming' \
    "download $DEMO_DIR/firmware-v1.bin 00010000 stop-after=1" \
    'flash status' | tee "$DEMO_DIR/part-1.log"

kill "$ECU_PID"
wait "$ECU_PID" 2>/dev/null || true
./build/m4_can_ecu "$DEMO_DIR/can_ecu.ini" > "$DEMO_DIR/ecu-restarted.log" 2>&1 &
ECU_PID=$!
sleep 1
kill -0 "$ECU_PID"

./build/m4_tester 127.0.0.1 "$PORT" 0002 \
    'session extended' unlock 'session programming' \
    "download $DEMO_DIR/firmware-v1.bin 00010000" \
    'flash status' | tee "$DEMO_DIR/part-2.log"

python3 - <<'PY'
from pathlib import Path
import struct
import zlib

root = Path('runtime/m3-demo')
source = (root / 'firmware-v1.bin').read_bytes()
container = (root / 'ecu_b/flash/firmware.bin').read_bytes()
assert container[:4] == b'M3FW'
address, size, expected_crc = struct.unpack('>III', container[4:16])
payload = container[16:-4]
assert address == 0x00010000
assert size == len(source) == 900
assert payload == source
assert expected_crc == zlib.crc32(payload) & 0xffffffff
assert struct.unpack('>I', container[-4:])[0] == zlib.crc32(container[:-4]) & 0xffffffff
print(f'INDEPENDENT_VERIFY=PASS bytes={size} crc32=0x{expected_crc:08X}')
PY

printf 'M3_RESUME_DEMO=PASS\n'
