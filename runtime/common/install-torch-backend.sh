#!/usr/bin/env bash
set -euo pipefail

# Use one official PyTorch index for the selected device. An extra index can
# otherwise select a CUDA wheel for a ROCm image. Offline mode never falls back
# to a public package index when the wheelhouse is empty.
case "${NAIM_RUNTIME_BACKEND:?Set the runtime backend}" in
  rocm) torch_index=https://download.pytorch.org/whl/rocm7.1 ;;
  cuda) torch_index=https://download.pytorch.org/whl/cu130 ;;
  cpu) torch_index=https://download.pytorch.org/whl/cpu ;;
  vulkan)
    echo 'This PyTorch executor requires an explicitly supported Vulkan implementation.' >&2
    exit 1 ;;
  *) echo 'Unsupported PyTorch runtime backend.' >&2; exit 1 ;;
esac

if [[ "${NAIM_TORCH_VALIDATE_ONLY:-0}" != 1 ]]; then
  torch_args=(--break-system-packages --prefer-binary)
  case "${NAIM_TORCH_NO_INDEX:-0}" in
    1|true|TRUE|yes|YES|on|ON) torch_args+=(--no-index) ;;
    *) torch_args+=(--index-url "$torch_index") ;;
  esac
  if [[ -n "${NAIM_TORCH_FIND_LINKS:-}" ]]; then
    torch_args+=(--find-links "$NAIM_TORCH_FIND_LINKS")
  fi
  torch_default_packages="torch torchaudio"
  if [[ "$NAIM_RUNTIME_BACKEND" == rocm ]]; then
    torch_default_packages="torch==2.10.0 torchaudio==2.10.0"
  fi
  read -r -a torch_packages <<< "${NAIM_TORCH_PACKAGES:-$torch_default_packages}"
  python3 -m pip install "${torch_args[@]}" "${torch_packages[@]}"
fi

python3 - <<'PY'
import os
import torch

backend = os.environ['NAIM_RUNTIME_BACKEND']
hip = getattr(torch.version, 'hip', None)
cuda = getattr(torch.version, 'cuda', None)
if backend == 'rocm' and not hip:
    raise SystemExit('The ROCm executor requires a HIP-enabled PyTorch build.')
if backend == 'cuda' and not cuda:
    raise SystemExit('The CUDA executor requires a CUDA-enabled PyTorch build.')
if backend == 'cpu' and (hip or cuda):
    raise SystemExit('The CPU executor requires a CPU PyTorch build.')
print('PyTorch backend verified:', backend)
PY
