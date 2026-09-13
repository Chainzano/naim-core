#!/bin/sh
# Build the official client with the image's Python ABI, not a host-mounted interpreter.
set -eu
client_root=${1:?Client root is required}
client_version=${2:?Client version is required}
python3 -m venv "$client_root"
"$client_root/bin/python" -m pip install --no-cache-dir \
  "huggingface_hub[hf-xet]==$client_version"
"$client_root/bin/python" -c \
  'import huggingface_hub, hf_xet, sys; assert huggingface_hub.__version__ == sys.argv[1]' \
  "$client_version"
HF_HUB_DISABLE_UPDATE_CHECK=1 "$client_root/bin/hf" --help >/dev/null
