#!/usr/bin/env bash
set -euo pipefail

interface="${1:-vcan0}"
if ! ip link show dev "$interface" >/dev/null 2>&1; then
    sudo modprobe vcan
    sudo ip link add dev "$interface" type vcan
fi
sudo ip link set dev "$interface" up
ip -details link show dev "$interface"
