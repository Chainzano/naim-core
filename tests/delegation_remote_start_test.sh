#!/usr/bin/env bash
#
# delegation_remote_start_test.sh
#
# Process-level harness for the delegated plane START flow — the second half
# of the delegation lifecycle (create + start on the REMOTE node):
#   * deploys two full naim nodes (node-a :28361, node-b :28362)
#     + one shared naim-server-connector (proxy :18360, WS :18361)
#   * node A is made to think it is OVERLOADED and node B FREE via the
#     NAIM_LOAD_OVERRIDE test seam (A=0.9, B=0.05), which pins the reported
#     load and bypasses real telemetry entirely — so the test stays
#     deterministic even when the machine's GPU is genuinely busy (~100%)
#   * a "web user" (service token issued on A) POSTs:
#       1. POST /api/v1/planes — intercepted by A's
#          CommunicationHttpService::TryProxyPlaneCreateRequest (isOverload
#          && status()==Ready), staged on B through the connector proxy
#          (planes row + delegated_from + desired state + event_log
#          'delegated-created' + model download job), plane stays 'stopped'
#       2. POST /api/v1/planes/<name>/start — the plane is already marked
#          delegated_on on A, so the lifecycle interceptor skips it and the
#          interaction proxy (TryProxyDelegatedPlaneRequest ->
#          ProxyInteractionJson) ships the start to B over the pair WS; B
#          executes the standard local StartPlane (state -> running,
#          event_log 'started', host_assignments queued) and B's HTTP
#          response is relayed back to the user by A verbatim
#   * asserted:
#       - A answers 200 {status:ok, action:start-plane} — that is B's local
#         start response, proving the start ran on the REMOTE node
#       - A's own plane row stays 'stopped' with delegated_on=node-a
#         (the start was NOT executed locally on the overloaded node A)
#       - B's plane row is 'running', B's event_log has 'started', B's
#         host_assignments table has the queued rollout, and B's log shows
#         "plane started"
#   * no hostd / docker / GPU needed: controller-side StartPlane flips the
#     state and enqueues the assignments; the real container rollout would
#     be consumed by hostd, which this test does not run (load is pinned via
#     NAIM_LOAD_OVERRIDE, GPU placement is satisfied by a seeded fake host
#     observation — see seed_gpu_observation)
#
# PASS (exit 0) = create + remote start flow works end-to-end.
# FAIL (exit 1) = the flow is broken, with diagnostics printed.
#
# Usage:
#   tests/delegation_remote_start_test.sh
#
# Env overrides:
#   NAIM_BUILD=1                  rebuild naim-controller + naim-server-connector first
#   NAIM_BUILD_DIR=<dir>          build dir with the binaries (default <repo>/build/linux/x64)
#   NAIM_TEST_CONNECTOR_PORT4     proxy legacy HTTP /ping port (default 18360)
#   NAIM_TEST_PROXY_WS_PORT4      proxy websocket port (default 18361)
#   NAIM_TEST_A_PORT4             node A controller port (default 28361)
#   NAIM_TEST_B_PORT4             node B controller port (default 28362)
#   NAIM_TEST_MODEL_PORT4         dummy model HTTP server port (default 18369)
#   NAIM_TEST_A_LOAD              pinned load of node A (default 0.9)
#   NAIM_TEST_B_LOAD              pinned load of node B (default 0.05)
#   NAIM_KEEP_WORKDIR=1           keep the temp work dir even on success
#
# Notes:
#   * naim-server-connector is configured through the NAIM_CONNECTOR_* env
#     vars (legacy HTTP port + WS proxy port); see
#     server-connector/src/connector_runtime_config_loader.cpp.
#   * naim-hostd is intentionally not started: create + staging + model
#     download + the controller-side start all run inside the controller
#     processes.

set -uo pipefail

ROOT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${NAIM_BUILD_DIR:-$ROOT_DIR/build/linux/x64}"
CONTROLLER_BIN="$BUILD_DIR/naim-controller"
CONNECTOR_BIN="$BUILD_DIR/naim-server-connector"

PROXY_WS_PORT="${NAIM_TEST_PROXY_WS_PORT4:-18361}"
CONNECTOR_PORT="${NAIM_TEST_CONNECTOR_PORT4:-18360}"
A_PORT="${NAIM_TEST_A_PORT4:-28361}"
B_PORT="${NAIM_TEST_B_PORT4:-28362}"
MODEL_PORT="${NAIM_TEST_MODEL_PORT4:-18369}"
A_LOAD="${NAIM_TEST_A_LOAD:-0.9}"
B_LOAD="${NAIM_TEST_B_LOAD:-0.05}"
NODE_A="node-a"
NODE_B="node-b"
PLANE="deleg-rs-1"
MODEL_URL="http://127.0.0.1:${MODEL_PORT}/model.gguf"

WORK="" MODEL_PID="" PROXY_PID="" A_PID="" B_PID=""
FAILURES=0
CHECKS=()

log()  { printf '\n\033[1;36m== %s ==\033[0m\n' "$*"; }
ok()   { printf '\033[1;32m[ OK ]\033[0m %s\n' "$*"; }
warn() { printf '\033[1;33m[WARN]\033[0m %s\n' "$*"; }
fail() { printf '\033[1;31m[FAIL]\033[0m %s\n' "$*"; }
die()  { fail "$*"; exit 1; }

# record <pass|fail> <name> [detail]
record() {
  local status=$1 name=$2 detail=${3:-}
  if [ "$status" = pass ]; then
    CHECKS+=("PASS|$name|"); ok "$name"
  else
    CHECKS+=("FAIL|$name|$detail"); FAILURES=$((FAILURES + 1)); fail "$name${detail:+ — $detail}"
  fi
}

port_free() {
  python3 - "$1" <<'PY'
import socket, sys
port = int(sys.argv[1])
s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
# Mirror the production listener (ControllerNetworkManager::CreateListenSocket
# sets SO_REUSEADDR), so a TIME_WAIT left by a previous run does not produce
# a false "port busy" verdict.
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
try:
    s.bind(("127.0.0.1", port))
except OSError:
    sys.exit(1)
finally:
    s.close()
PY
}

# Strict variant (no SO_REUSEADDR): mirrors the proxy's boost acceptor, which
# binds the WS port without SO_REUSEADDR and therefore fails over TIME_WAIT.
port_free_strict() {
  python3 - "$1" <<'PY'
import socket, sys
port = int(sys.argv[1])
s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
try:
    s.bind(("127.0.0.1", port))
except OSError:
    sys.exit(1)
finally:
    s.close()
PY
}

wait_http() { # wait_http <url> <timeout_s> [curl args...]
  local url=$1 timeout=$2; shift 2
  local deadline=$(( $(date +%s) + timeout ))
  while [ "$(date +%s)" -lt "$deadline" ]; do
    if curl -fsS -o /dev/null --max-time 2 "$@" "$url"; then return 0; fi
    sleep 0.5
  done
  return 1
}

db_sql() { # db_sql <db> <sql>  -> tab-separated rows on stdout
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

# Seed a fake host GPU observation into a controller DB. hostd does not run in
# this test, but StartPlane -> ResolveDesiredStateDynamicPlacements
# (ApplyObservedHostGpuInventory) reads host_observations to attach observed
# GPUs to the state's 'local-hostd' node. Without an observation, the plane
# create/start dies with "could not be assigned to any GPU".
seed_gpu_observation() { # seed_gpu_observation <db>
  python3 - "$1" <<'PY'
import sqlite3, sys
db = sys.argv[1]
gpu_json = (
    '{"contract_version":1,"degraded":false,"source":"remote-start-test-seed",'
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
        "VALUES (?, '', 'idle', 'remote-start test seed', '', '', '', ?, '', '', '', "
        " CURRENT_TIMESTAMP, CURRENT_TIMESTAMP)",
        ("local-hostd", gpu_json),
    )
    con.commit()
except sqlite3.Error as e:
    print("seed_gpu_observation failed: " + str(e), file=sys.stderr)
    sys.exit(1)
PY
}

issue_token() {
  local out
  out="$("$CONTROLLER_BIN" issue-service-account --name remote-start-test \
          --scopes planes:write,controller:read --ensure --db "$1" 2>&1)" \
    || { echo "issue-service-account failed: $out" >&2; return 1; }
  jq -r '.token' <<<"$out"
}

# Note on the payload:
#   - plane_mode=llm requires an `infer` object (v2 validator), which projects
#     the worker instances.
#   - worker.gpu_device is pinned to "0": ResolveDesiredStateDynamicPlacements
#     throws "could not be assigned to any GPU" for auto-placed workers when
#     the environment has no hostd GPU telemetry; a pinned gpu_device skips
#     auto-placement entirely, so no real GPU is needed.
plane_payload() { # plane_payload <plane_name>
  cat <<EOF
{
  "desired_state_v2": {
    "version": 2,
    "plane_name": "$1",
    "plane_mode": "llm",
    "model": {
      "source": {"type": "url", "url": "$MODEL_URL"},
      "served_model_name": "rs-test-model"
    },
    "runtime": {"engine": "llama.cpp", "workers": 1},
    "infer": {"replicas": 1},
    "worker": {"gpu_device": "0"}
  }
}
EOF
}

cleanup() {
  local p
  for p in "$A_PID" "$B_PID" "$PROXY_PID" "$MODEL_PID"; do
    if [ -n "$p" ]; then kill "$p" 2>/dev/null || true; fi
  done
  sleep 1
  for p in "$A_PID" "$B_PID" "$PROXY_PID" "$MODEL_PID"; do
    if [ -n "$p" ]; then kill -9 "$p" 2>/dev/null || true; fi
  done
  if [ -n "$WORK" ]; then
    if [ "${NAIM_KEEP_WORKDIR:-0}" = "1" ]; then
      warn "workdir kept: $WORK"
    elif [ "$FAILURES" -gt 0 ]; then
      warn "workdir kept for inspection: $WORK"
    else
      rm -rf "$WORK" 2>/dev/null || true
    fi
  fi
}
trap cleanup EXIT

log "precheck"
command -v curl >/dev/null || die "curl is required"
command -v jq >/dev/null || die "jq is required"
command -v python3 >/dev/null || die "python3 is required"

if [ "${NAIM_BUILD:-0}" = "1" ]; then
  command -v ninja >/dev/null || die "ninja is required for NAIM_BUILD=1"
  log "rebuilding (NAIM_BUILD=1)"
  ninja -C "$BUILD_DIR" naim-controller naim-server-connector || die "build failed"
fi

[ -x "$CONTROLLER_BIN" ] || die "missing $CONTROLLER_BIN (build first: ninja -C $BUILD_DIR naim-controller)"
[ -x "$CONNECTOR_BIN" ] || die "missing $CONNECTOR_BIN (build first: ninja -C $BUILD_DIR naim-server-connector)"

for p in "$CONNECTOR_PORT" "$A_PORT" "$B_PORT" "$MODEL_PORT"; do
  port_free "$p" || die "port $p is busy on 127.0.0.1 — free it or override (NAIM_TEST_*_PORT4)"
done
# The proxy WS acceptor (boost) binds WITHOUT SO_REUSEADDR, so TIME_WAIT
# sockets left by a previous run block the bind for ~60 s. Wait them out.
if ! port_free_strict "$PROXY_WS_PORT"; then
  warn "WS port $PROXY_WS_PORT has leftover TIME_WAIT from a previous run — waiting for it to clear (up to 70 s)"
  for i in $(seq 1 70); do
    port_free_strict "$PROXY_WS_PORT" && break
    sleep 1
  done
fi
if ! port_free_strict "$PROXY_WS_PORT"; then
  die "WS proxy port $PROXY_WS_PORT is busy on 127.0.0.1 — stop whatever holds it (override: NAIM_TEST_PROXY_WS_PORT4)"
fi

log "workdir"
WORK=$(mktemp -d "${TMPDIR:-/tmp}/naim-delegation-remote-start.XXXXXX") || die "mktemp failed"
mkdir -p "$WORK/models" "$WORK/a" "$WORK/b"
head -c 65536 /dev/zero | tr '\0' 'g' > "$WORK/models/model.gguf"
MODEL_SHA256=$(sha256sum "$WORK/models/model.gguf" | awk '{print $1}')
echo "workdir: $WORK"

log "model server :$MODEL_PORT (dummy model.gguf)"
( cd "$WORK/models" && exec python3 -m http.server "$MODEL_PORT" --bind 127.0.0.1 ) \
  >"$WORK/model-server.log" 2>&1 &
MODEL_PID=$!
wait_http "http://127.0.0.1:$MODEL_PORT/model.gguf" 15 || die "dummy model server did not come up"

log "connector proxy (legacy :$CONNECTOR_PORT, ws :$PROXY_WS_PORT)"
( cd "$WORK" && exec env NAIM_CONNECTOR_PORT="$CONNECTOR_PORT" NAIM_CONNECTOR_LISTEN_HOST=127.0.0.1 \
    NAIM_CONNECTOR_PROXY_PORT="$PROXY_WS_PORT" "$CONNECTOR_BIN" ) \
  >"$WORK/proxy.log" 2>&1 &
PROXY_PID=$!
wait_http "http://127.0.0.1:$CONNECTOR_PORT/ping" 15 || die "connector proxy /ping did not come up (see $WORK/proxy.log)"
python3 - "$PROXY_WS_PORT" <<'PY' || die "connector proxy WS port $PROXY_WS_PORT is not accepting connections (see $WORK/proxy.log)"
import socket, sys, time
port = int(sys.argv[1])
for _ in range(30):
    s = socket.socket()
    s.settimeout(0.5)
    try:
        s.connect(("127.0.0.1", port)); s.close(); sys.exit(0)
    except OSError:
        time.sleep(0.5)
    finally:
        s.close()
sys.exit(1)
PY

log "nodes: $NODE_A :$A_PORT (overloaded), $NODE_B :$B_PORT (free neighbour)"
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

# Plane upsert requires GPU placement to succeed, which requires host GPU
# telemetry for 'local-hostd'. hostd is not part of this test, so seed the
# observation directly into each controller DB (see seed_gpu_observation).
seed_gpu_observation "$WORK/a/controller.sqlite" || die "failed to seed GPU observation into A's DB"
seed_gpu_observation "$WORK/b/controller.sqlite" || die "failed to seed GPU observation into B's DB"
ok "seeded fake GPU '0' observation for local-hostd into A and B"

log "settle: waiting for the proxy to pair $NODE_A <-> $NODE_B (heartbeat 5 s)"
sleep 12

log "phase 1: delegated create $PLANE on $NODE_A must be staged on $NODE_B"
plane_payload "$PLANE" > "$WORK/payload.json"
RESP="$WORK/resp-create.json"
code="000"
delegated=""
budget_end=$(( $(date +%s) + 240 ))
attempt=0
while [ "$(date +%s)" -lt "$budget_end" ]; do
  attempt=$((attempt + 1))
  code=$(curl -s -o "$RESP" -w '%{http_code}' --max-time 45 \
    -X POST -H "Authorization: Bearer $TOKEN_A" -H 'Content-Type: application/json' \
    --data @"$WORK/payload.json" \
    "http://127.0.0.1:$A_PORT/api/v1/planes") || code="000"
  [ "$code" = "200" ] || { sleep 2; continue; }
  delegated=$(jq -r '.delegated // empty' "$RESP" 2>/dev/null || true)
  [ "$delegated" = "true" ] && break
  # 200 without delegated = the pair was not Ready yet and the create fell
  # back to a local create on A; retry once the pair is up.
  sleep 3
done
echo "  create http=$code delegated=${delegated:-none} attempts=$attempt"
[ -s "$RESP" ] && echo "  create body: $(head -c 400 "$RESP")"

record $([ "$code" = "200" ] && echo pass || echo fail) \
  "A answered HTTP 200 for the delegated create" "http=$code"
record $([ "$delegated" = "true" ] && echo pass || echo fail) \
  "A's response claims delegated:true (interceptor fired)" "body: $(head -c 300 "$RESP")"

if [ "$delegated" = "true" ]; then

  b_rows=$(db_sql "$WORK/b/controller.sqlite" "SELECT COUNT(*) FROM planes WHERE name='$PLANE'")
  record $([ "${b_rows:-0}" -ge 1 ] && echo pass || echo fail) \
    "B staged the delegated plane row" "rows: '${b_rows:-0}'"

  b_from=$(db_sql "$WORK/b/controller.sqlite" "SELECT delegated_from FROM planes WHERE name='$PLANE'")
  record $([ "$b_from" = "$NODE_A" ] && echo pass || echo fail) \
    "B row attributed delegated_from=$NODE_A" "got '$b_from'"

  b_events=$(db_sql "$WORK/b/controller.sqlite" "SELECT COUNT(*) FROM event_log WHERE plane_name='$PLANE' AND event_type='delegated-created'")
  record $([ "${b_events:-0}" -ge 1 ] && echo pass || echo fail) \
    "B event_log has 'delegated-created' for $PLANE" "count: '$b_events'"

  # FULL staging: the delegated model download must actually COMPLETE on B
  # (a delegated plane is only fully staged once its model is present there).
  dl_status=""
  for i in $(seq 1 90); do
    dl_status=$(db_sql "$WORK/b/controller.sqlite" "SELECT status FROM model_library_download_jobs WHERE target_root LIKE '%/delegated/$NODE_A/$PLANE%' LIMIT 1")
    [ "$dl_status" = "completed" ] && break
    [ "$dl_status" = "failed" ] && break
    sleep 1
  done
  record $([ "${dl_status:-none}" = "completed" ] && echo pass || echo fail) \
    "B model download COMPLETED for $PLANE" "status: '${dl_status:-none}'"

  dl_root="$WORK/b/models/delegated/$NODE_A/$PLANE"
  dl_sha=$(find "$dl_root" -name '*.gguf' -type f -exec cat {} + 2>/dev/null | sha256sum | awk '{print $1}')
  record $([ "${dl_sha:-none}" = "$MODEL_SHA256" ] && echo pass || echo fail) \
    "B downloaded model is byte-identical to A's served model (sha256)" "got='${dl_sha:-none}'"

  # The plane must be staged but NOT started yet: state stays 'stopped'.
  b_plane_state=$(db_sql "$WORK/b/controller.sqlite" "SELECT state FROM planes WHERE name='$PLANE'")
  record $([ "$b_plane_state" = "stopped" ] && echo pass || echo fail) \
    "B plane $PLANE is staged but NOT started before /start (state=stopped)" "state: '${b_plane_state:-none}'"

  a_delegated_on=$(db_sql "$WORK/a/controller.sqlite" "SELECT delegated_on FROM planes WHERE name='$PLANE'")
  record $([ "$a_delegated_on" = "$NODE_A" ] && echo pass || echo fail) \
    "A row $PLANE marked delegated_on=$NODE_A" "got '$a_delegated_on'"

  log "phase 2: user POSTs /start to $NODE_A — must EXECUTE on $NODE_B"
  RESP_START="$WORK/resp-start.json"
  start_code="000"
  for i in $(seq 1 3); do
    start_code=$(curl -s -o "$RESP_START" -w '%{http_code}' --max-time 150 \
      -X POST -H "Authorization: Bearer $TOKEN_A" \
      "http://127.0.0.1:$A_PORT/api/v1/planes/$PLANE/start") || start_code="000"
    [ "$start_code" = "200" ] && break
    sleep 5
  done
  echo "  start http=$start_code"
  [ -s "$RESP_START" ] && echo "  start body: $(head -c 400 "$RESP_START")"

  record $([ "$start_code" = "200" ] && echo pass || echo fail) \
    "A answered HTTP 200 for POST /start" "http=$start_code"
  start_action=$(jq -r '.action // empty' "$RESP_START" 2>/dev/null || true)
  record $([ "$start_action" = "start-plane" ] && echo pass || echo fail) \
    "A's /start response carries B's local action 'start-plane' (relayed)" \
    "body: $(head -c 300 "$RESP_START")"
  start_status=$(jq -r '.status // empty' "$RESP_START" 2>/dev/null || true)
  record $([ "$start_status" = "ok" ] && echo pass || echo fail) \
    "A's /start response reports status:ok" "body: $(head -c 300 "$RESP_START")"

  # B must be the one that actually started the plane.
  b_plane_state=$(db_sql "$WORK/b/controller.sqlite" "SELECT state FROM planes WHERE name='$PLANE'")
  record $([ "$b_plane_state" = "running" ] && echo pass || echo fail) \
    "B plane $PLANE is 'running' after the delegated start" "state: '${b_plane_state:-none}'"

  b_started_events=$(db_sql "$WORK/b/controller.sqlite" "SELECT COUNT(*) FROM event_log WHERE plane_name='$PLANE' AND event_type='started'")
  record $([ "${b_started_events:-0}" -ge 1 ] && echo pass || echo fail) \
    "B event_log has 'started' for $PLANE" "count: '$b_started_events'"

  b_assignments=$(db_sql "$WORK/b/controller.sqlite" "SELECT COUNT(*) FROM host_assignments WHERE plane_name='$PLANE'")
  record $([ "${b_assignments:-0}" -ge 1 ] && echo pass || echo fail) \
    "B queued host_assignments for $PLANE (rollout dispatched)" "count: '$b_assignments'"

  # The local StartPlane stdout is captured into the action payload's
  # 'output' field (RunControllerActionResult swaps std::cout's rdbuf), so
  # the relayed response carries the line even though B's process log does
  # not. Checking it here proves the local start path ran on B.
  start_output=$(jq -r '.output // empty' "$RESP_START" 2>/dev/null || true)
  if printf '%s' "$start_output" | grep -q "plane started: $PLANE"; then
    record pass "start response output shows 'plane started: $PLANE' (local StartPlane ran on B)" \
      "output: $(printf '%s' "$start_output" | head -c 200)"
  else
    record fail "start response output shows 'plane started: $PLANE' (local StartPlane ran on B)" \
      "output: $(printf '%s' "$start_output" | head -c 200)"
  fi

  # The start must NOT have run locally on the overloaded node A: its row
  # stays 'stopped' and keeps the delegated_on mark.
  a_plane_state=$(db_sql "$WORK/a/controller.sqlite" "SELECT state FROM planes WHERE name='$PLANE'")
  record $([ "$a_plane_state" = "stopped" ] && echo pass || echo fail) \
    "A plane $PLANE is still 'stopped' (the start ran on B, not on A)" "state: '${a_plane_state:-none}'"
  a_delegated_on=$(db_sql "$WORK/a/controller.sqlite" "SELECT delegated_on FROM planes WHERE name='$PLANE'")
  record $([ "$a_delegated_on" = "$NODE_A" ] && echo pass || echo fail) \
    "A row still delegated_on=$NODE_A after the start" "got '$a_delegated_on'"

else
  warn "create was not delegated — skipping the /start phase (see diagnostics above)"
fi

log "summary"
passes=0
for c in "${CHECKS[@]}"; do
  st="${c%%|*}"; rest="${c#*|}"; name="${rest%%|*}"
  if [ "$st" = "PASS" ]; then
    printf '  \033[1;32mPASS\033[0m %s\n' "$name"; passes=$((passes + 1))
  else
    detail="${rest#*|}"
    printf '  \033[1;31mFAIL\033[0m %s\n' "$name"
    if [ -n "$detail" ]; then
      printf '%s\n' "$detail" | sed 's/^/       /'
    fi
  fi
done
total=${#CHECKS[@]}
echo
if [ "$FAILURES" -eq 0 ]; then
  echo "RESULT: PASS — all $passes/$total assertions held."
  echo "The delegated create + start flow works end-to-end: the create sent to"
  echo "the overloaded node $NODE_A was staged on $NODE_B, and the user's /start"
  echo "sent to $NODE_A was relayed through the pair and EXECUTED on $NODE_B"
  echo "(state=running, 'started' event, host assignments queued), while $NODE_A"
  echo "kept its row stopped with delegated_on=$NODE_A."
  exit 0
else
  echo "RESULT: FAIL — $FAILURES of $total assertions failed (see above)."
  echo "If the create did not delegate: check isOverload() && status()==Ready"
  echo "in node A's log (a 200 without 'delegated' = local fallback). If the"
  echo "start did not reach B: check the interaction proxy path in $WORK/a and"
  echo "$WORK/b controller logs and resp-start.json ('.output' must carry"
  echo "'plane started: $PLANE' — RunControllerActionResult captures stdout)."
  exit 1
fi






