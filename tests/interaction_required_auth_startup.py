"""An isolated Interaction must stop before listening without its private key."""
import os
import subprocess
import sys

result = subprocess.run([sys.argv[1]], env={
    "PATH": "/usr/bin:/bin", "NAIM_INTERACTION_REQUIRE_TOKEN": "1",
    "NAIM_INTERACTION_LISTEN_HOST": "127.0.0.1", "NAIM_INTERACTION_PORT": "0",
    "NAIM_INTERACTION_UPSTREAM_BASE": "http://127.0.0.1:1/v1",
    "NAIM_CONTROLLER_URL": "http://127.0.0.1:1"},
    capture_output=True, timeout=5)
assert result.returncode == 1
assert b"requires an Interaction service token" in result.stderr
assert b"booting" not in result.stdout
print("private_interaction_missing_key_denied=true")
