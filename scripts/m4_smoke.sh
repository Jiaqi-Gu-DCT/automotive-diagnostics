#!/usr/bin/env bash
set -euo pipefail

# Run from the project root after m4_gateway and m4_can_ecu are ready.
host="${1:-127.0.0.1}"
port="${2:-13400}"

./build/m4_tester "$host" "$port" 0002 \
    'read F190' \
    'dtc list' \
    'session extended' \
    unlock \
    'write F190 LSVAU2180N2000002' \
    'read F190' \
    'tester present' \
    'tester quiet'

./build/m4_tester "$host" "$port" 0001 \
    'read F190' \
    'dtc supported'
