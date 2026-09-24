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

# Verify the normal daemon path too. The smoke-test command has different startup arguments.
for attempt in 1 2 3; do
  container_id="$("${docker_cmd[@]}" run -d --network none --memory 2g --cpus 2 \
    --entrypoint /runtime/browsing/entrypoint.sh "${image}")"
  ready=false
  for poll in {1..15}; do
    if [[ "$("${docker_cmd[@]}" inspect --format '{{.State.Running}}' "${container_id}")" != true ]]; then
      break
    fi
    status="$("${docker_cmd[@]}" exec "${container_id}" /usr/bin/curl -fsS --max-time 1 \
      http://127.0.0.1:18130/v1/webgateway/status 2>/dev/null || true)"
    if [[ "${status}" == *'"rendered_browser_ready":true'* ]]; then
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
  cleanup
  container_id=""
done
printf 'WebGateway JavaScript and normal startup checks passed\n'
