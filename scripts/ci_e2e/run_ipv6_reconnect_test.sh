#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 mp0rta and mqvpn contributors
# run_ipv6_reconnect_test.sh — IPv6 routes across reconnects E2E test
#
# Verifies that the client's IPv6 catch-all routes (::/1 and 8000::/1 via the
# TUN) follow each connection: a client that reconnects to a server which no
# longer offers IPv6 leaves the host's IPv6 outside the tunnel, and gets the
# routes back when IPv6 is offered again.
#
# Topology:
#   vpn-client-6r                  vpn-server-6r
#     veth-c-6r ────────────────── veth-s-6r
#     192.168.60.1/24              192.168.60.2/24
#     2001:db8:60::1/64            2001:db8:60::2/64
#                                  dummy-6r: 2001:db8:61::1/64
#
# The client's IPv6 default route goes via the server, so 2001:db8:61::1 is
# a host it reaches over IPv6 outside the tunnel, inside ::/1.
#
# Test steps:
#   1. Server with --subnet6: routes set, IPv6 goes through the tunnel
#   2. Server restarted without --subnet6, the client reconnects: no IPv6
#      routes into the tunnel, 2001:db8:61::1 answers outside it
#   3. Server restarted with --subnet6, the client reconnects: routes back
#
# Usage: sudo ./scripts/ci_e2e/run_ipv6_reconnect_test.sh [path-to-mqvpn-binary]

set -e

source "$(dirname "$0")/sanitizer_check.sh"
source "$(dirname "$0")/e2e_lib.sh"

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
MQVPN="${1:-${SCRIPT_DIR}/../../build/mqvpn}"

if [ ! -f "$MQVPN" ]; then
    echo "error: mqvpn binary not found at $MQVPN"
    echo "Build first: mkdir build && cd build && cmake .. && make"
    exit 1
fi

MQVPN="$(realpath "$MQVPN")"
WORK_DIR="$(mktemp -d)"

# Generate PSK
PSK=$("$MQVPN" --genkey 2>/dev/null)
echo "Generated PSK: ${PSK}"

# Generate self-signed cert
echo "Generating self-signed certificate..."
openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 \
    -keyout "${WORK_DIR}/server.key" -out "${WORK_DIR}/server.crt" \
    -days 365 -nodes -subj "/CN=mqvpn-v6rc-test" 2>/dev/null

SUBNET="10.0.0.0/24"
SUBNET6="fd00:abcd::/112"
OUTSIDE6="2001:db8:61::1"
RECONNECT_WAIT=30 # seconds the client gets to come back after a restart

NS_S="vpn-server-6r"
NS_C="vpn-client-6r"

SERVER_PID=""
SERVER_LOG=""
CLIENT_PID=""
SANITIZER_FAIL=0

cleanup() {
    echo ""
    echo "Cleaning up..."
    stop_and_check_sanitizer "$CLIENT_PID" "client" "${WORK_DIR}/client.log" || SANITIZER_FAIL=1
    stop_and_check_sanitizer "$SERVER_PID" "server" "$SERVER_LOG" || SANITIZER_FAIL=1
    sleep 1
    ip netns del "$NS_S" 2>/dev/null || true
    ip netns del "$NS_C" 2>/dev/null || true
    ip link del veth-c-6r 2>/dev/null || true
    rm -rf "$WORK_DIR"
    if [ "$SANITIZER_FAIL" -ne 0 ]; then
        echo "FAIL: sanitizer errors detected"
        exit 1
    fi
}
trap cleanup EXIT

dump_logs() {
    local f
    for f in "${WORK_DIR}"/server_*.log "${WORK_DIR}/client.log"; do
        echo ""
        echo "--- $(basename "$f") ---"
        cat "$f"
    done
    echo ""
    echo "--- client IPv6 routes ---"
    ip netns exec "$NS_C" ip -6 route show || true
}

# Clean any leftover namespaces from previous runs
ip netns del "$NS_S" 2>/dev/null || true
ip netns del "$NS_C" 2>/dev/null || true
ip link del veth-c-6r 2>/dev/null || true

echo "=== Setting up network namespaces (dual-stack underlay) ==="
ip netns add "$NS_S"
ip netns add "$NS_C"

ip link add veth-c-6r type veth peer name veth-s-6r
ip link set veth-c-6r netns "$NS_C"
ip link set veth-s-6r netns "$NS_S"

ip netns exec "$NS_C" sysctl -w net.ipv6.conf.all.disable_ipv6=0 >/dev/null
ip netns exec "$NS_S" sysctl -w net.ipv6.conf.all.disable_ipv6=0 >/dev/null
ip netns exec "$NS_C" sysctl -w net.ipv6.conf.veth-c-6r.accept_dad=0 >/dev/null
ip netns exec "$NS_S" sysctl -w net.ipv6.conf.veth-s-6r.accept_dad=0 >/dev/null

ip netns exec "$NS_C" ip addr add 192.168.60.1/24 dev veth-c-6r
ip netns exec "$NS_S" ip addr add 192.168.60.2/24 dev veth-s-6r
ip netns exec "$NS_C" ip addr add 2001:db8:60::1/64 dev veth-c-6r nodad
ip netns exec "$NS_S" ip addr add 2001:db8:60::2/64 dev veth-s-6r nodad
ip netns exec "$NS_C" ip link set veth-c-6r up
ip netns exec "$NS_S" ip link set veth-s-6r up
ip netns exec "$NS_C" ip link set lo up
ip netns exec "$NS_S" ip link set lo up

ip netns exec "$NS_S" ip link add dummy-6r type dummy
ip netns exec "$NS_S" ip addr add "${OUTSIDE6}/64" dev dummy-6r nodad
ip netns exec "$NS_S" ip link set dummy-6r up

ip netns exec "$NS_C" ip route add default via 192.168.60.2 dev veth-c-6r
ip netns exec "$NS_C" ip -6 route add default via 2001:db8:60::2 dev veth-c-6r

echo "=== Verifying underlay connectivity ==="
ip netns exec "$NS_C" ping -c 1 -W 2 192.168.60.2 >/dev/null
echo "OK: client -> server underlay (IPv4)"
ip netns exec "$NS_C" ping -6 -c 1 -W 2 "$OUTSIDE6" >/dev/null
echo "OK: client -> ${OUTSIDE6} outside the tunnel (IPv6)"

# start_server <n> [extra args...]
start_server() {
    SERVER_LOG="${WORK_DIR}/server_$1.log"
    shift
    ip netns exec "$NS_S" "$MQVPN" \
        --mode server \
        --listen 192.168.60.2:4433 \
        --subnet "$SUBNET" \
        "$@" \
        --cert "${WORK_DIR}/server.crt" \
        --key "${WORK_DIR}/server.key" \
        --auth-key "$PSK" \
        --log-level debug > "$SERVER_LOG" 2>&1 &
    SERVER_PID=$!
    if ! wait_for_log "$SERVER_LOG" "mqvpn server ready" 10; then
        echo "=== FAIL: server did not become ready ==="
        cat "$SERVER_LOG"
        exit 1
    fi
    echo "Server running (PID $SERVER_PID)${*:+ with $*}"
}

# wait_tunnel <client log line>: the TUN set up again after that line, and
# IPv4 through it. The routes are set right after the log line, in the same
# callback, so the ping also shows they are in place.
wait_tunnel() {
    if ! wait_for_log_after "${WORK_DIR}/client.log" "TUN mqvpn0 configured" \
            "$1" "$RECONNECT_WAIT"; then
        echo "=== FAIL: client did not set its TUN up within ${RECONNECT_WAIT}s ==="
        dump_logs
        exit 1
    fi
    if ! ip netns exec "$NS_C" ping -c 3 -W 2 10.0.0.1 >/dev/null; then
        echo "=== FAIL: no IPv4 through the tunnel ==="
        dump_logs
        exit 1
    fi
}

# restart_server <n> [extra args...]: replace the server and wait for the
# client to reconnect
restart_server() {
    MARK=$(wc -l < "${WORK_DIR}/client.log")
    stop_and_check_sanitizer "$SERVER_PID" "server" "$SERVER_LOG" || SANITIZER_FAIL=1
    SERVER_PID=""
    start_server "$@"
    wait_tunnel "$MARK"
    echo "Client reconnected"
}

# assigned_v6 <client log line>: the client got an IPv6 address after it
assigned_v6() {
    tail -n "+$(($1 + 1))" "${WORK_DIR}/client.log" | grep -q "ADDRESS_ASSIGN: IPv6"
}

# check_v6_routes <present|absent>: ::/1 and 8000::/1 via mqvpn0
check_v6_routes() {
    local want="$1" routes prefix
    routes=$(ip netns exec "$NS_C" ip -6 route show)
    for prefix in "::/1" "8000::/1"; do
        if grep -qE "^${prefix} dev mqvpn0( |$)" <<<"$routes"; then
            if [ "$want" = present ]; then
                echo "OK: ${prefix} via mqvpn0"
            else
                echo "FAIL: ${prefix} still routed into the tunnel"
                FAIL=1
            fi
        elif [ "$want" = present ]; then
            echo "FAIL: ${prefix} not routed via mqvpn0"
            FAIL=1
        else
            echo "OK: no ${prefix} via mqvpn0"
        fi
    done
}

start_server 1 --subnet6 "$SUBNET6"

echo "=== Starting VPN client (reconnect enabled) ==="
ip netns exec "$NS_C" "$MQVPN" \
    --mode client \
    --server 192.168.60.2:4433 \
    --auth-key "$PSK" \
    --insecure \
    --log-level debug > "${WORK_DIR}/client.log" 2>&1 &
CLIENT_PID=$!
wait_tunnel 0

# ---- Test 1: IPv6 offered ----
echo ""
echo "=== Test 1: server with IPv6 ==="
FAIL=0
check_v6_routes present
if ip netns exec "$NS_C" ping -6 -c 3 -W 2 fd00:abcd::1 >/dev/null; then
    echo "OK: fd00:abcd::1 answers through the tunnel"
else
    echo "FAIL: no IPv6 through the tunnel"
    FAIL=1
fi
if [ "$FAIL" -ne 0 ]; then
    echo "=== Test 1 (IPv6 offered): FAIL ==="
    dump_logs
    exit 1
fi
echo "=== Test 1 (IPv6 offered): PASS ==="

# ---- Test 2: reconnect to a server without IPv6 ----
echo ""
echo "=== Test 2: reconnect to a server without IPv6 ==="
restart_server 2
FAIL=0
if assigned_v6 "$MARK"; then
    echo "FAIL: the server without --subnet6 assigned an IPv6 address"
    FAIL=1
fi
check_v6_routes absent
if ip netns exec "$NS_C" ip -6 route get "$OUTSIDE6" | grep -q "dev mqvpn0"; then
    echo "FAIL: ${OUTSIDE6} is routed into the tunnel"
    FAIL=1
fi
if ip netns exec "$NS_C" ping -6 -c 3 -W 2 "$OUTSIDE6" >/dev/null; then
    echo "OK: ${OUTSIDE6} answers outside the tunnel"
else
    echo "FAIL: no answer from ${OUTSIDE6}: the host's IPv6 goes nowhere"
    FAIL=1
fi
if [ "$FAIL" -ne 0 ]; then
    echo "=== Test 2 (reconnect without IPv6): FAIL ==="
    dump_logs
    exit 1
fi
echo "=== Test 2 (reconnect without IPv6): PASS ==="

# ---- Test 3: IPv6 offered again ----
echo ""
echo "=== Test 3: reconnect to a server with IPv6 again ==="
restart_server 3 --subnet6 "$SUBNET6"
FAIL=0
if ! assigned_v6 "$MARK"; then
    echo "FAIL: no IPv6 address assigned"
    FAIL=1
fi
check_v6_routes present
if ip netns exec "$NS_C" ping -6 -c 3 -W 2 fd00:abcd::1 >/dev/null; then
    echo "OK: fd00:abcd::1 answers through the tunnel"
else
    echo "FAIL: no IPv6 through the tunnel"
    FAIL=1
fi
if [ "$FAIL" -ne 0 ]; then
    echo "=== Test 3 (IPv6 offered again): FAIL ==="
    dump_logs
    exit 1
fi
echo "=== Test 3 (IPv6 offered again): PASS ==="

echo ""
echo "=== All IPv6 reconnect tests PASSED ==="
