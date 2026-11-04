#!/usr/bin/env bash
set -euo pipefail
image="${1:?image required}"
shift
docker_cmd=("$@")
if [[ ${#docker_cmd[@]} -eq 0 ]]; then docker_cmd=(docker); fi
container_id=""
cleanup() {
  if [[ -n "${container_id}" ]]; then
    "${docker_cmd[@]}" rm -f "${container_id}" >/dev/null 2>&1 || true
  fi
}
trap cleanup EXIT

"${docker_cmd[@]}" run --rm --network none --memory 2g --cpus 2 \
  --entrypoint /runtime/bin/naim-webgatewayd "${image}" --cef-smoke-test

# The normal daemon requires released outbound operations and does not start
# an unrestricted local browser. The isolated smoke command above tests CEF.
for attempt in 1 2 3; do
  container_id="$("${docker_cmd[@]}" run -d --network none --memory 2g --cpus 2 \
    --entrypoint /runtime/browsing/entrypoint.sh "${image}")"
  ready=false
  for poll in {1..15}; do
    if [[ "$("${docker_cmd[@]}" inspect --format '{{.State.Running}}' "${container_id}")" != true ]]; then
      break
    fi
    status="$("${docker_cmd[@]}" exec "${container_id}" /usr/bin/curl --disable --noproxy '*' -fsS --max-time 1 \
      http://127.0.0.1:18130/v1/webgateway/status 2>/dev/null || true)"
    if python3 - "${status}" <<'PY'
import json
import sys
try:
    status = json.loads(sys.argv[1])
except (ValueError, TypeError):
    raise SystemExit(1)
expected = {
    "ready": True, "webgateway_ready": True, "cef_build_enabled": True,
    "cef_runtime_enabled": False, "rendered_browser_ready": False,
    "browser_session_enabled": False, "session_backend": "broker_fallback",
    "outbound_boundary_required": True, "data_release_required": True,
}
if not isinstance(status, dict) or any(
        type(status.get(key)) is not type(value) or status.get(key) != value
        for key, value in expected.items()):
    raise SystemExit(1)
PY
    then
      ready=true
      break
    fi
    sleep 1
  done
  if [[ "${ready}" != true ]]; then
    "${docker_cmd[@]}" logs --tail 30 "${container_id}" >&2
    echo "error: WebGateway normal startup failed (${attempt}/3)" >&2
    exit 1
  fi
  denial="$("${docker_cmd[@]}" exec "${container_id}" /usr/bin/curl --disable --noproxy '*' -sS --max-time 3 \
    -H 'Content-Type: application/json' -d '{"url":"https://example.com"}' -w '\n%{http_code}' \
    http://127.0.0.1:18130/v1/webgateway/fetch)"
  python3 - "${denial}" <<'PY'
import json
import sys
body, code = sys.argv[1].rsplit("\n", 1)
response = json.loads(body)
if code != "403" or response.get("error", {}).get("code") != "egress_release_required":
    raise SystemExit("WebGateway accepted or misclassified an unapproved public operation")
PY
  cleanup
  container_id=""
done
printf 'WebGateway JavaScript and managed-boundary startup checks passed\n'
