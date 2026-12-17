#!/usr/bin/env bash
# Fork only: T10b of scripts/ci_e2e/run_client_mgmt_ipc_test.sh, N times
# against one busy host (--max-conn 1, a holder that completed its hello), with
# a tally of mqvpnctl's exit codes and outputs.
#   scripts/probe/t10b_loop.sh [build-dir] [N]
set -uo pipefail
B=${1:-build}
N=${2:-1000}
HOST=$B/tests/mgmt_endpoint_host
RAW=$B/tests/mgmt_raw_client
CTL=$B/mqvpnctl
case "$(uname -s)" in
    MINGW* | MSYS*)
        HOST=$B/tests/Release/mgmt_endpoint_host.exe
        RAW=$B/tests/Release/mgmt_raw_client.exe
        CTL=$B/Release/mqvpnctl.exe
        ;;
esac
T=$(mktemp -d "${RUNNER_TEMP:-/tmp}/t10b.XXXXXX")
S=$T/busy.sock
"$HOST" "$S" --max-conn 1 --stop-file "$T/stop" >"$T/host.out" 2>"$T/host.err" &
HP=$!
for _ in $(seq 1 100); do
    grep -q 'listening on' "$T/host.out" && break
    sleep 0.1
done
HELLO='{"jsonrpc":"2.0","id":1,"method":"system.hello","params":{"cmp_versions":["1.0"]}}'
"$RAW" "$S" --lines 0 --timeout-ms 600000 --payload "$HELLO"$'\n' >"$T/hold.out" 2>&1 &
RP=$!
for _ in $(seq 1 100); do
    grep -q '"result"' "$T/hold.out" && break
    sleep 0.1
done
if ! grep -q '"result"' "$T/hold.out"; then
    echo "holder not served: $(cat "$T/hold.out") host: $(cat "$T/host.err")"
    exit 1
fi
: >"$T/tally"
t0=$(date +%s)
for _ in $(seq 1 "$N"); do
    out=$("$CTL" --endpoint "$S" --json version 2>&1)
    echo "exit=$? $out" >>"$T/tally"
done
t1=$(date +%s)
echo "T10b loop: $N mqvpnctl runs in $((t1 - t0)) s against a full host ($(uname -s))"
sort "$T/tally" | uniq -c | sort -rn
kill "$RP" 2>/dev/null
wait "$RP" 2>/dev/null
touch "$T/stop"
wait "$HP"
echo "host exit=$?"
bad=$(grep -vc 'MQVPN_CLIENT_BUSY' "$T/tally")
rm -rf "$T"
[ "$bad" -eq 0 ]
