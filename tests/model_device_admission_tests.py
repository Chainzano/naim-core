"""Real character-node admission in an existing private Linux mount namespace."""

import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile

if (not hasattr(os, "geteuid") or os.geteuid() != 0 or
        os.environ.get("NAIM_BOUNDARY_PRIVATE_MOUNT_NS") != "1" or
        os.readlink("/proc/self/ns/mnt") == os.readlink("/proc/1/ns/mnt")):
    print("Requires the isolated Linux root fixture; no GPU is used")
    raise SystemExit(77)

probe = str(Path(sys.argv[1]).resolve())
controls = 0
with tempfile.TemporaryDirectory(prefix="model-devices-", dir="/run") as root:
    devices = Path(root) / "dev"
    devices.mkdir()
    dri = devices / "dri"
    dri.mkdir()
    (dri / "by-path").mkdir()
    render = dri / "renderD128"
    kfd = devices / "kfd"
    for node in (render, kfd, devices / "null"):
        os.mknod(node, stat.S_IFCHR | 0o660, os.makedev(1, 3))
        node.chmod(0o660)
        os.chown(node, 0, 4444)
    (devices / "null").chmod(0o666)
    subprocess.run(["/usr/bin/mount", "--bind", str(devices), "/dev"], check=True)
    try:
        def invoke(backend="vulkan", allowed=True, group=True, ordinary=False, voice=False):
            global controls
            argv = [probe, backend, "/dev/dri/renderD129" if ordinary else "/dev/dri/renderD128"]
            if ordinary or voice:
                argv.append("ordinary" if ordinary else "voice")
            result = subprocess.run(argv,
                                    capture_output=True, text=True, timeout=5)
            assert (result.returncode == 0) == allowed, result.stderr
            if allowed:
                expected_user = 'user: "10003:10003"' if voice else 'user: "10004:10004"'
                assert (expected_user in result.stdout) != ordinary
                assert ('      - "4444"' in result.stdout) == group
                assert '      - "0"' not in result.stdout
                assert '      - "10002"' not in result.stdout
            controls += 1

        invoke()
        invoke("rocm")
        invoke(group=False, ordinary=True)
        os.chown(render, 0, 0)
        render.chmod(0o666)
        invoke(group=False)
        os.chown(render, 0, 4444)
        render.chmod(0o660)
        os.chown(render, 0, 10004)
        invoke(group=False)
        invoke(voice=True, allowed=False)
        os.chown(render, 0, 10003)
        invoke(voice=True, group=False)
        for group in (0, 10002, 10003):
            os.chown(render, 0, group)
            invoke(allowed=False)
        os.chown(render, 10003, 4444)
        invoke(allowed=False)
        os.chown(render, 0, 4444)
        render.unlink()
        render.symlink_to("/dev/null")
        invoke(allowed=False)
        render.unlink()
        render.write_text("not a device")
        invoke(allowed=False)
        render.unlink()
        (dri / "by-path").rmdir()
        dri.rmdir()
        dri.symlink_to(devices)
        invoke(allowed=False)
    finally:
        subprocess.run(["/usr/bin/umount", "/dev"], check=True)
print(f"model device admission: {controls} controls passed; no GPU/model access")
