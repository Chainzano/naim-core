#!/usr/bin/env bash
set -euo pipefail

command_name=${1:-}
if [[ "$command_name" == timeout && ${2:-} == --signal=TERM && ${3:-} == --kill-after=5s ]]; then
  command_name=${5:-}
fi

# Prefer the base HSA runtime only on the tested gfx1151 stack. Leave mixed
# GPU hosts and other ROCm versions on their normal runtime.
if [[ ( "$command_name" == python3 || "$command_name" == torchrun ) \
      && -f /runtime/training/.gfx1151-hsa-compat && -c /dev/kfd ]]; then
  topology=(/sys/class/kfd/kfd/topology/nodes/*/properties)
  if awk '
    $1 == "gfx_target_version" && $2 == 110501 { found = 1 }
    $1 == "gfx_target_version" && $2 != 0 && $2 != 110501 { other = 1 }
    END { exit !(found && !other) }
  ' "${topology[@]}" 2>/dev/null; then
    export LD_PRELOAD="/opt/rocm-7.2.4/lib/libhsa-runtime64.so.1${LD_PRELOAD:+:$LD_PRELOAD}"
  fi
fi

exec "$@"
