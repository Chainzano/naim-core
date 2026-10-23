#!/usr/bin/env bash
#
# delegation_integration_test.sh
#
# Process-level harness for the delegated plane-create FLOW:
#   * deploys two full naim nodes (node-a :28081, node-b :28082)
#     + one shared naim-server-connector (proxy :18300, WS :18301)
#   * node A is made to think it is OVERLOADED and node B FREE via the
#     NAIM_LOAD_OVERRIDE test seam (A=0.9, B=0.05), which pins the reported
#     load and bypasses real telemetry entirely — so the test stays
#     deterministic even when the machine's GPU is genuinely busy (~100%)
#   * a "web user" POSTs a create-plane request to the OVERLOADED node A
#   * expected: A's interceptor (CommunicationHttpService::
#     TryProxyPlaneCreateRequest) catches the request because
#     isOverload() && status()==Ready, stages it on B through the
#     connector proxy, and B accepts it (planes row + delegated_from +
#     desired state + event_log "delegated-created" + model download job)
#   * the plane is NEVER started — no real GPU/model is needed; load is
#     pinned purely via NAIM_LOAD_OVERRIDE (see above), and GPU placement is
#     satisfied by a seeded fake host observation (seed_gpu_observation).
#   * B's staging functions are asserted FULLY: the delegated model download
#     must COMPLETE and its file must be present on B, and the plane must
#     remain 'stopped' (staged but never started).
#
# PASS (exit 0) = the delegation flow works end-to-end: the request sent to
# the overloaded node A was intercepted, delegated through the proxy, and
# accepted by node B.
# FAIL (exit 1) = the flow is broken (interception did not fire, the proxy
# did not deliver, or B did not accept), with diagnostics printed.
#
# Optional extra phase (default OFF): NAIM_TEST_BUG_PHASE=1 additionally
# reproduces the silent failure documented in
#   naim-docs/references/delegated-plane-create-ready-failure.md
# by killing the proxy and asserting that A still answers HTTP 200
# {delegated:true} for a new plane although B has no trace of it. In that
# mode PASS = the documented bug reproduced as well.
#
# Usage:
#   tests/delegation_integration_test.sh
#
# Env overrides:
#   NAIM_BUILD=1                  rebuild naim-controller + naim-server-connector first
#   NAIM_BUILD_DIR=<dir>          build dir with the binaries (default <repo>/build/linux/x64)
#   NAIM_TEST_CONNECTOR_PORT      proxy legacy HTTP /ping port (default 18300)
#   NAIM_TEST_A_PORT              node A controller port (default 28081)
#   NAIM_TEST_B_PORT              node B controller port (default 28082)
#   NAIM_TEST_MODEL_PORT          dummy model HTTP server port (default 18099)
#   NAIM_TEST_BUG_PHASE=1         also run the dead-proxy silent-drop repro
#   NAIM_KEEP_WORKDIR=1           keep the temp work dir even on success
#
# Notes:
#   * The websocket proxy port is FIXED at 18301: naim-server-connector only
#     accepts --listen-host/--listen-port (legacy HTTP); the WS port comes
#     from ConnectorRuntimeConfig::listen_proxy_port (hardcoded default).
#   * naim-hostd is intentionally not started: create + staging + model
#     download all run inside the controller processes.

set -u

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${NAIM_BUILD_DIR:-$REPO_ROOT/build/linux/x64}"
CONTROLLER_BIN="$BUILD_DIR/naim-controller"
CONNECTOR_BIN="$BUILD_DIR/naim-server-connector"

PROXY_WS_PORT=18301
CONNECTOR_PORT="${NAIM_TEST_CONNECTOR_PORT:-18300}"
A_PORT="${NAIM_TEST_A_PORT:-28081}"
B_PORT="${NAIM_TEST_B_PORT:-28082}"
MODEL_PORT="${NAIM_TEST_MODEL_PORT:-18099}"

NODE_A="node-a"
NODE_B="node-b"
PLANE_OK="deleg-plane-1"
PLANE_BUG="deleg-plane-2"
MODEL_URL="http://127.0.0.1:${MODEL_PORT}/model.gguf"

WORK=""
MODEL_PID=""
PROXY_PID=""
A_PID=""
B_PID=""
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
# this test, but ApplyDesiredState -> ResolveDesiredStateDynamicPlacements
# (ApplyObservedHostGpuInventory) reads host_observations to attach observed
# GPUs to the state's 'local-hostd' node (the default node the v2 renderer
# creates). Without an observation, every plane create dies with
#   "could not be assigned to any GPU" (auto placement) or
#   "pins missing gpu '0' on node 'local-hostd'" (pinned device).
seed_gpu_observation() { # seed_gpu_observation <db>
  python3 - "$1" <<'PY'
import sqlite3, sys
db = sys.argv[1]
gpu_json = (
    '{"contract_version":1,"degraded":false,"source":"delegation-test-seed",'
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
        "VALUES (?, '', 'idle', 'delegation test seed', '', '', '', ?, '', '', '', "
        " CURRENT_TIMESTAMP, CURRENT_TIMESTAMP)",
        ("local-hostd", gpu_json),
    )
    con.commit()
except sqlite3.Error as e:
    print("seed_gpu_observation failed: " + str(e), file=sys.stderr)
    sys.exit(1)
PY
}

issue_token() { # issue_token <db>
  local out
  out=$("$CONTROLLER_BIN" issue-service-account --name delegation-test \
          --scopes planes:write,controller:read --ensure --db "$1" 2>&1) \
    || { echo "issue-service-account failed: $out" >&2; return 1; }
  jq -r '.token' <<<"$out"
}

# Note on the payload:
#   - plane_mode=llm requires an `infer` object (v2 validator: "llm planes
#     require infer object"), which projects the worker instances.
#   - worker.gpu_device is pinned to "0": ResolveDesiredStateDynamicPlacements
#     throws "could not be assigned to any GPU" for auto-placed workers when
#     the environment has no hostd GPU telemetry (which this test lacks).
#     A pinned gpu_device skips auto-placement entirely, so no real GPU is
#     needed — the test never starts the plane.
plane_payload() { # plane_payload <plane_name>
  cat <<EOF
{
  "desired_state_v2": {
    "version": 2,
    "plane_name": "$1",
    "plane_mode": "llm",
    "model": {
      "source": {"type": "url", "url": "$MODEL_URL"},
      "served_model_name": "deleg-test-model"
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
  port_free "$p" || die "port $p is busy on 127.0.0.1 — free it or override (NAIM_TEST_CONNECTOR_PORT / _A_PORT / _B_PORT / _MODEL_PORT)"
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
  die "WS proxy port $PROXY_WS_PORT is busy on 127.0.0.1. naim-server-connector hardcodes this port (ConnectorRuntimeConfig::listen_proxy_port) and binds it without SO_REUSEADDR, so stop whatever holds it (e.g. a running naim connector)."
fi

log "workdir"
WORK=$(mktemp -d "${TMPDIR:-/tmp}/naim-delegation-test.XXXXXX") || die "mktemp failed"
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
( cd "$WORK" && exec env NAIM_CONNECTOR_PORT="$CONNECTOR_PORT" NAIM_CONNECTOR_LISTEN_HOST=127.0.0.1 "$CONNECTOR_BIN" ) \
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

( cd "$WORK/a" && exec env NAIM_HOSTD_NODE_NAME="$NODE_A" NAIM_LOAD_OVERRIDE=0.9 \
    "$CONTROLLER_BIN" serve \
    --db "$WORK/a/controller.sqlite" \
    --listen-host 127.0.0.1 --listen-port "$A_PORT" \
    --connector-host 127.0.0.1 --connector-port "$CONNECTOR_PORT" \
    --connector-proxy-port "$PROXY_WS_PORT" ) >"$WORK/a/controller.log" 2>&1 &
A_PID=$!

( cd "$WORK/b" && exec env NAIM_HOSTD_NODE_NAME="$NODE_B" NAIM_LOAD_OVERRIDE=0.05 \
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


log "happy path: delegated create $PLANE_OK must be staged on $NODE_B"
plane_payload "$PLANE_OK" > "$WORK/payload-ok.json"
RESP_OK="$WORK/resp-ok.json"
happy=1
budget_end=$(( $(date +%s) + 240 ))
attempt=0
code=000
while [ "$(date +%s)" -lt "$budget_end" ]; do
  attempt=$((attempt + 1))
  code=$(curl -s -o "$RESP_OK" -w '%{http_code}' --max-time 45 \
    -X POST -H "Authorization: Bearer $TOKEN_A" -H 'Content-Type: application/json' \
    --data-binary @"$WORK/payload-ok.json" \
    "http://127.0.0.1:$A_PORT/api/v1/planes") || code=000
  delegated=$(jq -r '.delegated // empty' "$RESP_OK" 2>/dev/null || true)
  if [ "$code" = "200" ] && [ "$delegated" = "true" ]; then
    happy=0
    break
  fi
  sleep 3
done
if [ "$happy" = 0 ]; then
  ok "POST /api/v1/planes on A -> 200 delegated:true (attempt $attempt)"
else
  record fail "happy path: A answered delegated:true" \
    "never after $attempt attempts (last http=$code); body: $(head -c 300 "$RESP_OK" 2>/dev/null); node A log tail: $(tail -n 5 "$WORK/a/controller.log" 2>/dev/null | tr '\n' ' ' | head -c 400); proxy log tail: $(tail -n 5 "$WORK/proxy.log" 2>/dev/null | tr '\n' ' ' | head -c 300)"
fi

if [ "$happy" = 0 ]; then
  a_on=$(db_sql "$WORK/a/controller.sqlite" "SELECT delegated_on FROM planes WHERE name='$PLANE_OK'")
  record $([ "$a_on" = "$NODE_A" ] && echo pass || echo fail) \
    "A row $PLANE_OK marked delegated_on=$NODE_A" "got '$a_on'"

  b_from=$(db_sql "$WORK/b/controller.sqlite" "SELECT delegated_from FROM planes WHERE name='$PLANE_OK'")
  record $([ "$b_from" = "$NODE_A" ] && echo pass || echo fail) \
    "B row $PLANE_OK exists with delegated_from=$NODE_A" "got '$b_from'"

  b_state_len=$(db_sql "$WORK/b/controller.sqlite" "SELECT length(desired_state_json) FROM planes WHERE name='$PLANE_OK'")
  record $([ "${b_state_len:-0}" -gt 0 ] && echo pass || echo fail) \
    "B holds the delegated desired state" "desired_state_json length: '$b_state_len'"

  b_events=$(db_sql "$WORK/b/controller.sqlite" "SELECT COUNT(*) FROM event_log WHERE plane_name='$PLANE_OK' AND event_type='delegated-created'")
  record $([ "${b_events:-0}" -ge 1 ] && echo pass || echo fail) \
    "B event_log has 'delegated-created' for $PLANE_OK" "count: '$b_events'"

  b_jobs=$(db_sql "$WORK/b/controller.sqlite" "SELECT COUNT(*) FROM model_library_download_jobs WHERE target_root LIKE '%/delegated/$NODE_A/$PLANE_OK%'")
  record $([ "${b_jobs:-0}" -ge 1 ] && echo pass || echo fail) \
    "B enqueued a model-library download job for $PLANE_OK" "count: '$b_jobs'"

  # FULL delegation: the delegated model download must actually COMPLETE on B
  # (hard assertion, not soft). A delegated plane is only fully staged once its
  # model is present on the receiving node.
  dl_status=""
  for i in $(seq 1 90); do
    dl_status=$(db_sql "$WORK/b/controller.sqlite" "SELECT status FROM model_library_download_jobs WHERE target_root LIKE '%/delegated/$NODE_A/$PLANE_OK%' LIMIT 1")
    [ "$dl_status" = "completed" ] && break
    [ "$dl_status" = "failed" ] && break
    sleep 1
  done
  record $([ "${dl_status:-none}" = "completed" ] && echo pass || echo fail) \
    "B model download COMPLETED for $PLANE_OK" "status: '${dl_status:-none}'"

  # And the model file must actually be present on B's delegated root.
  dl_root="$WORK/b/models/delegated/$NODE_A/$PLANE_OK"
  dl_files=$(find "$dl_root" -type f 2>/dev/null | wc -l | tr -d '[:space:]')
  dl_bytes=$(find "$dl_root" -type f -exec cat {} + 2>/dev/null | wc -c | tr -d '[:space:]')
  record $([ "${dl_files:-0}" -ge 1 ] && echo pass || echo fail) \
    "B delegated model file present under $dl_root" "files: '$dl_files' bytes: '${dl_bytes:-0}'"

  # Hard integrity check: the model B downloaded must be BYTE-IDENTICAL to the
  # model A served (proves a real, correct download — not just a non-empty file).
  dl_sha=$(find "$dl_root" -name '*.gguf' -type f -exec cat {} + 2>/dev/null | sha256sum | awk '{print $1}')
  record $([ "${dl_sha:-none}" = "$MODEL_SHA256" ] && echo pass || echo fail) \
    "B downloaded model is byte-identical to A's served model (sha256)" "src=$MODEL_SHA256 got='${dl_sha:-none}'"

  # The delegated desired state on B must actually reference the model (proof
  # the state was transferred, not just present).
  b_state_refs_model=$(db_sql "$WORK/b/controller.sqlite" "SELECT COUNT(*) FROM planes WHERE name='$PLANE_OK' AND desired_state_json LIKE '%${MODEL_URL}%';")
  record $([ "${b_state_refs_model:-0}" -ge 1 ] && echo pass || echo fail) \
    "B delegated desired_state references the model URL" "rows: '$b_state_refs_model'"

  # The plane must be staged but NEVER started on B: state stays 'stopped'.
  b_plane_state=$(db_sql "$WORK/b/controller.sqlite" "SELECT state FROM planes WHERE name='$PLANE_OK'")
  record $([ "$b_plane_state" = "stopped" ] && echo pass || echo fail) \
    "B plane $PLANE_OK is staged but NOT started (state=stopped)" "state: '${b_plane_state:-none}'"
fi


if [ "${NAIM_TEST_BUG_PHASE:-0}" = "1" ]; then

log "killing connector proxy (reproducing the A<->proxy session loss)"
kill -TERM "$PROXY_PID" 2>/dev/null || true
for i in $(seq 1 50); do
  kill -0 "$PROXY_PID" 2>/dev/null || break
  sleep 0.1
done
if kill -0 "$PROXY_PID" 2>/dev/null; then
  kill -9 "$PROXY_PID" 2>/dev/null || true
fi
PROXY_PID=""
sleep 6  # let A's dead session register (HandleError prints only, resets nothing)
ok "proxy terminated; A's Ready status is (per the bug) never reset"

log "bug repro: POST $PLANE_BUG to A with the dead proxy session"
plane_payload "$PLANE_BUG" > "$WORK/payload-bug.json"
RESP_BUG="$WORK/resp-bug.json"
t0=$(date +%s)
code=$(curl -s -o "$RESP_BUG" -w '%{http_code}' --max-time 60 \
  -X POST -H "Authorization: Bearer $TOKEN_A" -H 'Content-Type: application/json' \
  --data-binary @"$WORK/payload-bug.json" \
  "http://127.0.0.1:$A_PORT/api/v1/planes") || code=000
t1=$(date +%s)
elapsed=$((t1 - t0))
echo "    http=$code elapsed=${elapsed}s body=$(head -c 300 "$RESP_BUG" 2>/dev/null)"

record $([ "$code" = "200" ] && echo pass || echo fail) \
  "bug: A still answers HTTP 200" "got $code; body: $(head -c 300 "$RESP_BUG" 2>/dev/null)"
delegated=$(jq -r '.delegated // empty' "$RESP_BUG" 2>/dev/null || true)
record $([ "$delegated" = "true" ] && echo pass || echo fail) \
  "bug: response claims delegated:true" "body: $(head -c 300 "$RESP_BUG" 2>/dev/null)"
record $([ "$elapsed" -ge 25 ] && echo pass || echo fail) \
  "bug: request blocked ~30 s in WaitProxyPlanStatusStaged" "elapsed=${elapsed}s (expect >= 25)"
a_on_bug=$(db_sql "$WORK/a/controller.sqlite" "SELECT delegated_on FROM planes WHERE name='$PLANE_BUG'")
record $([ "$a_on_bug" = "$NODE_A" ] && echo pass || echo fail) \
  "bug: A row $PLANE_BUG marked delegated_on=$NODE_A despite the dead session" "got '$a_on_bug'"
b_bug=$(db_sql "$WORK/b/controller.sqlite" "SELECT COUNT(*) FROM planes WHERE name='$PLANE_BUG'")
record $([ "$b_bug" = "0" ] && echo pass || echo fail) \
  "bug: B has NO row for $PLANE_BUG (nothing was staged)" "rows=$b_bug"

else
  log "skipping dead-proxy bug phase (set NAIM_TEST_BUG_PHASE=1 to enable)"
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
  if [ "${NAIM_TEST_BUG_PHASE:-0}" = "1" ]; then
    echo "The delegation flow works end-to-end, AND the silent failure documented in"
    echo "  naim-docs/references/delegated-plane-create-ready-failure.md"
    echo "reproduced exactly: after the proxy died, A (frozen in Ready) returned"
    echo "HTTP 200 delegated:true for $PLANE_BUG although $NODE_B has no trace"
    echo "of the plane — start_plan_meta was silently dropped and the 30 s"
    echo "staged-ack timeout was treated as success."
  else
    echo "The delegation flow works end-to-end: the create request sent to the"
    echo "overloaded node $NODE_A was intercepted, delegated through the"
    echo "connector proxy, and accepted by $NODE_B."
  fi
  exit 0
else
  echo "RESULT: FAIL — $FAILURES of $total assertions failed (see above)."
  echo "The delegation flow is broken. If 'A answered delegated:true' failed,"
  echo "check whether the interceptor fired at all in node A's log"
  echo "(isOverload() && status()==Ready), and inspect the response body:"
  echo "a local 500 = the request fell through to local create and hit the"
  echo "capacity gate; a local 200 without 'delegated' = interception skipped."
  exit 1
fi
