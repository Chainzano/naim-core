#!/usr/bin/env bash
#
# delegation_reconnect_test.sh
#
# Regression test for the WS RECONNECTION path in the connector delegation
# pipeline. Covers two independent bugs that were fixed:
#
#   1. CLIENT (controller): a dropped proxy WS used to be terminal. The
#      Connect() path gave up on the first failure, the OnDisconnect handler
#      was a no-op, and ProxyAsyncSession::Start swallowed connect/handshake
#      errors — so after a proxy restart a node stayed disconnected forever
#      and never delegated again.
#   2. PROXY: when one node of a pair disconnected, the partner was not told
#      the pair was gone (it lingered in Ready), and a brand-new pair only
#      notified the overloaded side, not the free side.
#
# Scenario:
#   * Bring up proxy + node A (overloaded) + node B (free); wait for the pair.
#   * Kill the PROXY (hard) so both WS sessions drop mid-flight.
#   * Restart the proxy with the same ports (in-memory pairing state is reset).
#   * The controllers must notice the dead socket, re-dial the proxy, re-send
#     their heartbeats, and the proxy must re-form the A<->B pair.
#   * A create on A must then be DELEGATED to B (proves the pair is live again).
#
# Pre-fix this FAILS (after the proxy restart the nodes never re-pair, so the
# create falls back to a LOCAL create on A and B has no row). set -uo pipefail
set -uo pipefail

ROOT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${NAIM_BUILD_DIR:-$ROOT_DIR/build/linux/x64}"
CONTROLLER_BIN="$BUILD_DIR/naim-controller"
CONNECTOR_BIN="$BUILD_DIR/naim-server-connector"

PROXY_WS_PORT="${NAIM_TEST_PROXY_WS_PORT:-18371}"
CONNECTOR_PORT="${NAIM_TEST_CONNECTOR_PORT3:-18370}"
A_PORT="${NAIM_TEST_A_PORT3:-28371}"
B_PORT="${NAIM_TEST_B_PORT3:-28372}"
MODEL_PORT="${NAIM_TEST_MODEL_PORT3:-18379}"
A_LOAD="${NAIM_TEST_A_LOAD:-0.6}"
B_LOAD="${NAIM_TEST_B_LOAD:-0.1}"
NODE_A="node-a"
NODE_B="node-b"
PLANE="deleg-rc-1"
MODEL_URL="http://127.0.0.1:${MODEL_PORT}/model.gguf"

WORK="" MODEL_PID="" PROXY_PID="" A_PID="" B_PID=""
FAILURES=0
CHECKS=()

log()  { printf '\n\033[1;36m== %s ==\033[0m\n' "$*"; }
ok()   { printf '\033[1;32m[ OK ]\033[0m %s\n' "$*"; }
warn() { printf '\033[1;33m[WARN]\033[0m %s\n' "$*"; }
fail() { printf '\033[1;31m[FAIL]\033[0m %s\n' "$*"; }
die()  { fail "$*"; exit 1; }

record() {
  local status=$1 name=$2 detail=${3:-}
  if [ "$status" = pass ]; then
    CHECKS+=("PASS|$name|"); ok "$name"
  else
    CHECKS+=("FAIL|$name|$detail"); FAILURES=$((FAILURES + 1)); fail "$name${detail:+ — $detail}"
  fi
}

wait_http() {
  local url=$1 timeout=$2; shift 2
  local deadline=$(( $(date +%s) + timeout ))
  while [ "$(date +%s)" -lt "$deadline" ]; do
    if curl -fsS -o /dev/null --max-time 2 "$@" "$url"; then return 0; fi
    sleep 0.5
  done
  return 1
}

db_sql() {
  python3 - "$1" "$2" <<'PY'
import sqlite3, sys
db, sql = sys.argv[1], sys.argv[2]
con = sqlite3.connect("file:" + db + "?mode=ro", uri=True, timeout=5)
try:
    for row in con.execute(sql):
        print("\t".join("" if v is None else str(v) for v in row))
except sqlite3.Error as e:
    print("SQL_ERROR " + str(e), file=sys.stderr)
    sys.exit(2)
PY
}

issue_token() {
  local out
  out="$("$CONTROLLER_BIN" issue-service-account --name reconnect-test \
          --scopes planes:write,controller:read --ensure --db "$1" 2>&1)" \
    || { echo "issue-service-account failed: $out" >&2; return 1; }
  jq -r '.token' <<<"$out"
}

# Seed a fake local-hostd GPU '0' observation so the in-place scheduling policy
# (worker pins gpu '0' on node 'local-hostd') can validate the create. Mirrors
# delegation_deadzone_test.sh exactly.
seed_gpu_observation() {
  python3 - "$1" <<'PY'
import sqlite3, sys
db = sys.argv[1]
gpu_json = (
    '{"contract_version":1,"degraded":false,"source":"reconnect-test-seed",'
    '"collected_at":"2026-01-01T00:00:00Z","devices":[{"gpu_device":"0",'
    '"total_vram_mb":16384,"used_vram_mb":0,"free_vram_mb":16384,'
    '"gpu_utilization_pct":0,"temperature_c":40,"temperature_available":true,'
    '"processes":[]}]}'
)
con = sqlite3.connect(db, timeout=10)
try:
    con.execute(
        "INSERT OR REPLACE INTO host_observations "
        "(node_name, plane_name, status, status_message, observed_state_json, "
        " runtime_status_json, instance_runtime_json, gpu_telemetry_json, "
        " disk_telemetry_json, network_telemetry_json, cpu_telemetry_json, "
        " heartbeat_at, updated_at) "
        "VALUES (?, '', 'idle', 'reconnect test seed', '', '', '', ?, '', '', '', "
        " CURRENT_TIMESTAMP, CURRENT_TIMESTAMP)",
        ("local-hostd", gpu_json),
    )
    con.commit()
except sqlite3.Error as e:
    print("seed_gpu_observation failed: " + str(e), file=sys.stderr)
    sys.exit(1)
PY
}

plane_payload() {
  cat <<EOF
{
  "desired_state_v2": {
    "version": 2,
    "plane_name": "$1",
    "plane_mode": "llm",
    "model": {"source": {"type": "url", "url": "$MODEL_URL"}, "served_model_name": "rc-test-model"},
    "runtime": {"engine": "llama.cpp", "workers": 1},
    "infer": {"replicas": 1},
    "worker": {"gpu_device": "0"}
  }
}
EOF
}

wait_for_port() {
  local port=$1 timeout=$2
  local deadline=$(( $(date +%s) + timeout ))
  while [ "$(date +%s)" -lt "$deadline" ]; do
    if python3 - "$port" <<'PY' 2>/dev/null
import socket, sys
s = socket.socket(); s.settimeout(1)
try:
    s.connect(("127.0.0.1", int(sys.argv[1]))); s.close(); sys.exit(0)
except OSError:
    sys.exit(1)
PY
    then return 0; fi
    sleep 0.5
  done
  return 1
}

start_proxy() {
  ( cd "$WORK" && exec env NAIM_CONNECTOR_PORT="$CONNECTOR_PORT" NAIM_CONNECTOR_LISTEN_HOST=127.0.0.1 NAIM_CONNECTOR_PROXY_PORT="$PROXY_WS_PORT" "$CONNECTOR_BIN" ) \
    >"$WORK/proxy.log" 2>&1 &
  PROXY_PID=$!
  wait_http "http://127.0.0.1:$CONNECTOR_PORT/ping" 20 || die "connector proxy /ping did not come up (see $WORK/proxy.log)"
  # The WS listener is a separate acceptor; wait for it specifically so the
  # nodes can re-dial it (this is the port the controllers reconnect to).
  wait_for_port "$PROXY_WS_PORT" 20 || die "connector proxy WS :$PROXY_WS_PORT did not come up (see $WORK/proxy.log)"
}

cleanup() {
  local p
  for p in "$A_PID" "$B_PID" "$PROXY_PID" "$MODEL_PID"; do
    [ -n "$p" ] && kill "$p" 2>/dev/null || true
  done
  sleep 1
  for p in "$A_PID" "$B_PID" "$PROXY_PID" "$MODEL_PID"; do
    [ -n "$p" ] && kill -9 "$p" 2>/dev/null || true
  done
  if [ -n "$WORK" ]; then
    if [ "${NAIM_KEEP_WORKDIR:-0}" = "1" ]; then
      warn "workdir kept: $WORK"
    else
      rm -rf "$WORK" 2>/dev/null || true
    fi
  fi
}

log "precheck"
command -v curl >/dev/null || die "curl is required"
command -v jq >/dev/null || die "jq is required"
command -v python3 >/dev/null || die "python3 is required"
[ -x "$CONTROLLER_BIN" ] || die "missing $CONTROLLER_BIN (build first)"
[ -x "$CONNECTOR_BIN" ] || die "missing $CONNECTOR_BIN (build first)"
for p in "$CONNECTOR_PORT" "$A_PORT" "$B_PORT" "$MODEL_PORT" "$PROXY_WS_PORT"; do
  python3 - "$p" <<'PY' || die "port $p busy — free it or override"
import socket, sys
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
try:
    s.bind(("127.0.0.1", int(sys.argv[1]))); sys.exit(0)
except OSError:
    sys.exit(1)
PY
done

log "workdir"
WORK=$(mktemp -d "${TMPDIR:-/tmp}/naim-reconnect-test.XXXXXX") || die "mktemp failed"
mkdir -p "$WORK/models" "$WORK/a" "$WORK/b"
head -c 16384 /dev/zero | tr '\0' 'g' > "$WORK/models/model.gguf"
echo "workdir: $WORK"

log "model server :$MODEL_PORT"
( cd "$WORK/models" && exec python3 -m http.server "$MODEL_PORT" --bind 127.0.0.1 ) \
  >"$WORK/model-server.log" 2>&1 &
MODEL_PID=$!
wait_http "http://127.0.0.1:$MODEL_PORT/model.gguf" 15 || die "dummy model server did not come up"

log "connector proxy (legacy :$CONNECTOR_PORT, ws :$PROXY_WS_PORT)  [attempt 1]"
start_proxy

log "nodes: $NODE_A :$A_PORT (load=$A_LOAD), $NODE_B :$B_PORT (load=$B_LOAD)"
"$CONTROLLER_BIN" init-db --db "$WORK/a/controller.sqlite" >/dev/null 2>&1 || die "init-db (A) failed"
"$CONTROLLER_BIN" init-db --db "$WORK/b/controller.sqlite" >/dev/null 2>&1 || die "init-db (B) failed"
TOKEN_A=$(issue_token "$WORK/a/controller.sqlite") || die "could not issue service token for A"
TOKEN_B=$(issue_token "$WORK/b/controller.sqlite") || die "could not issue service token for B"

( cd "$WORK/a" && exec env NAIM_HOSTD_NODE_NAME="$NODE_A" NAIM_LOAD_OVERRIDE="$A_LOAD" \
    "$CONTROLLER_BIN" serve \
    --db "$WORK/a/controller.sqlite" \
    --listen-host 127.0.0.1 --listen-port "$A_PORT" \
    --connector-host 127.0.0.1 --connector-port "$CONNECTOR_PORT" \
    --connector-proxy-port "$PROXY_WS_PORT" ) >"$WORK/a/controller.log" 2>&1 &
A_PID=$!

( cd "$WORK/b" && exec env NAIM_HOSTD_NODE_NAME="$NODE_B" NAIM_LOAD_OVERRIDE="$B_LOAD" \
    NAIM_NODE_MODEL_LIBRARY_ROOTS="$WORK/b/models" \
    "$CONTROLLER_BIN" serve \
    --db "$WORK/b/controller.sqlite" \
    --listen-host 127.0.0.1 --listen-port "$B_PORT" \
    --connector-host 127.0.0.1 --connector-port "$CONNECTOR_PORT" \
    --connector-proxy-port "$PROXY_WS_PORT" ) >"$WORK/b/controller.log" 2>&1 &
B_PID=$!

wait_http "http://127.0.0.1:$A_PORT/api/v1/planes" 90 -H "Authorization: Bearer $TOKEN_A" \
  || die "node A HTTP did not come up (see $WORK/a/controller.log)"
wait_http "http://127.0.0.1:$B_PORT/api/v1/planes" 90 -H "Authorization: Bearer $TOKEN_B" \
  || die "node B HTTP did not come up (see $WORK/b/controller.log)"
ok "both controllers answer authenticated GET /api/v1/planes"

seed_gpu_observation "$WORK/a/controller.sqlite" || die "failed to seed GPU observation into A's DB"
seed_gpu_observation "$WORK/b/controller.sqlite" || die "failed to seed GPU observation into B's DB"
ok "seeded fake GPU '0' observation for local-hostd for A and B"

log "settle: waiting for the proxy to pair $NODE_A <-> $NODE_B (heartbeat 5 s)"
sleep 12

log "KILL the proxy (hard) so both WS sessions drop mid-flight"
kill -9 "$PROXY_PID" 2>/dev/null || true
wait "$PROXY_PID" 2>/dev/null || true
PROXY_PID=""
ok "proxy killed; both node WS sessions should now be dead"
sleep 2

log "restart the proxy with the SAME ports (in-memory pairing state is reset)"
start_proxy
ok "proxy is back up on ws :$PROXY_WS_PORT"

log "settle: controllers must notice the dead socket, re-dial, re-heartbeat, re-pair"
sleep 15

log "create $PLANE on $NODE_A — must be DELEGATED to $NODE_B after reconnect"
plane_payload "$PLANE" > "$WORK/payload.json"
RESP="$WORK/resp.json"
code="000"
for i in $(seq 1 6); do
  code=$(curl -sS -o "$RESP" -w '%{http_code}' --max-time 40 \
    -X POST "http://127.0.0.1:$A_PORT/api/v1/planes" \
    -H "Authorization: Bearer $TOKEN_A" -H 'Content-Type: application/json' \
    --data @"$WORK/payload.json" 2>"$WORK/curl.err") || code="000"
  [ "$code" = "200" ] && break
  sleep 1
done
echo "  create http=$code"
[ -s "$RESP" ] && echo "  create body: $(head -c 400 "$RESP")"

b_rows=$(db_sql "$WORK/b/controller.sqlite" "SELECT COUNT(*) FROM planes WHERE name='$PLANE'")
a_rows=$(db_sql "$WORK/a/controller.sqlite" "SELECT COUNT(*) FROM planes WHERE name='$PLANE'")
a_delegated_on=$(db_sql "$WORK/a/controller.sqlite" "SELECT delegated_on FROM planes WHERE name='$PLANE'")

record $([ "${b_rows:-0}" -ge 1 ] && echo pass || echo fail) \
  "after proxy restart the pair re-formed and the create was delegated to B" \
  "B rows: '${b_rows:-0}' (A rows: '${a_rows:-0}', A delegated_on: '${a_delegated_on:-none}')"

log "summary"
for c in "${CHECKS[@]}"; do
  IFS='|' read -r st name detail <<<"$c"
  printf '  %s %s%s\n' "$st" "$name" "${detail:+ — $detail}"
done
echo
if [ "$FAILURES" -gt 0 ]; then
  echo "RESULT: FAIL — $FAILURES assertion(s) failed."
  echo "Reconnect broken: after the proxy restart the controllers did not re-dial"
  echo "and re-pair, so the create fell back to a LOCAL create on $NODE_A."
  echo "Inspect $WORK/a/controller.log, $WORK/b/controller.log, $WORK/proxy.log."
  exit 1
else
  echo "RESULT: PASS — the controllers reconnected to the restarted proxy and the pair was restored."
  exit 0
fi
trap cleanup EXIT