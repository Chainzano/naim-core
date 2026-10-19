#!/usr/bin/env bash
set -euo pipefail

source_path="${1:?source artifact required}"
target_path="${2:?target path required}"
case "${NAIM_RUNTIME_ARTIFACT_STAGING:-copy}" in
  copy)
    cp -R -- "${source_path}" "${target_path}"
    ;;
  hardlink)
    # Only the isolated, locked release worktree enables this mode. Nothing
    # writes to the completed native artifacts while Docker reads the context.
    cp -al -- "${source_path}" "${target_path}"
    ;;
  *)
    echo "error: use copy or hardlink for runtime artifact staging" >&2
    exit 1
    ;;
esac
