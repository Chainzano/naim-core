#!/usr/bin/env python3
"""Delegate the cgroup of one skill-runner container to its service user.

The operator installs this program at a fixed root-controlled path
(/usr/lib/naim/security/skill-runner-cgroup.py; the hostd image has it at the
same path). hostd runs it after `docker compose up` for each skill-runner
service of the plane. It needs the host cgroup2 hierarchy at /sys/fs/cgroup:
on the host, or in a hostd container with the host cgroup namespace.

The skill runner puts each program into its own cgroup with the call limits.
It mounts a new cgroup2 file system in its own namespaces; the root of that
mount is the cgroup of the container. The program changes the owner of that
cgroup directory and of its cgroup.procs, cgroup.threads and
cgroup.subtree_control files to the service user, as the kernel cgroup v2
"Delegation" rules say. The limit files of the container cgroup stay owned by
root, so the container cannot raise its own limits.
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import re
import subprocess

DOCKER = ["/usr/bin/docker", "--host", "unix:///var/run/docker.sock"]
ENVIRONMENT = {"PATH": "/usr/sbin:/usr/bin:/sbin:/bin", "HOME": "/nonexistent", "LANG": "C"}
CGROUP_ROOT = Path("/sys/fs/cgroup")
SERVICE_USER = 18170
SERVICE_ROLE = "skill-runner"
DELEGATED_FILES = ("cgroup.procs", "cgroup.threads", "cgroup.subtree_control")
CONTAINER_NAME = re.compile(r"[a-zA-Z0-9][a-zA-Z0-9_.-]{0,254}")


def check_container(info):
    """Return the container ID after the policy checks."""
    container_id = info.get("Id", "")
    config = info.get("Config") or {}
    host = info.get("HostConfig") or {}
    state = info.get("State") or {}
    if not re.fullmatch("[a-f0-9]{64}", container_id):
        raise ValueError("invalid container ID")
    if (config.get("Labels") or {}).get("naim.role") != SERVICE_ROLE:
        raise ValueError("the container is not a skill-runner service")
    if config.get("User") != f"{SERVICE_USER}:{SERVICE_USER}":
        raise ValueError("the skill-runner container must run as its service user")
    if host.get("Privileged") or not host.get("ReadonlyRootfs") or \
            "ALL" not in (host.get("CapDrop") or []):
        raise ValueError("the skill-runner container is not confined")
    if host.get("CgroupnsMode") not in ("private", ""):
        raise ValueError("the skill-runner container needs a private cgroup namespace")
    if not state.get("Running"):
        raise ValueError("the skill-runner container is not running")
    return container_id


def container_scope(driver, cgroup_parent, container_id):
    """Return the cgroup path of the container below the cgroup2 root.

    The path follows the Docker cgroup driver: `<slice>/docker-<id>.scope`
    for systemd (default slice system.slice) and `<parent>/<id>` for cgroupfs
    (default parent /docker). It does not use /proc/<pid>/cgroup, so the
    helper works also in a hostd container with the host cgroup namespace.
    """
    parent = cgroup_parent or ""
    if driver == "systemd":
        parent = parent or "system.slice"
        if not re.fullmatch(r"[a-zA-Z0-9_.@-]+\.slice", parent):
            raise ValueError("invalid systemd cgroup parent")
        # systemd nests a-b.slice in a.slice.
        names = parent[:-len(".slice")].split("-")
        parts = ["-".join(names[:index]) + ".slice" for index in range(1, len(names) + 1)]
        return "/".join(parts + [f"docker-{container_id}.scope"])
    if driver == "cgroupfs":
        parts = [part for part in (parent or "/docker").split("/") if part]
        if not parts or any(part in (".", "..") or not re.fullmatch(r"[a-zA-Z0-9_.@-]+", part)
                            for part in parts):
            raise ValueError("invalid cgroupfs cgroup parent")
        return "/".join(parts + [container_id])
    raise ValueError("unknown Docker cgroup driver")


def delegate(directory, uid=SERVICE_USER):
    flags = os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC
    descriptor = os.open(directory, flags)
    try:
        if not os.path.exists(os.path.join(f"/proc/self/fd/{descriptor}", "cgroup.controllers")):
            raise ValueError("the container cgroup is not a cgroup2 directory")
        os.fchown(descriptor, uid, uid)
        for name in DELEGATED_FILES:
            os.chown(name, uid, uid, dir_fd=descriptor, follow_symlinks=False)
    finally:
        os.close(descriptor)


def docker(*args):
    return subprocess.run([*DOCKER, *args], check=True, capture_output=True, text=True,
                          env=ENVIRONMENT, close_fds=True).stdout


def inspect(container):
    rows = json.loads(docker("container", "inspect", container))
    if len(rows) != 1:
        raise ValueError("container lookup is ambiguous")
    return rows[0]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("container")
    args = parser.parse_args()
    if os.geteuid() != 0:
        raise SystemExit("skill-runner cgroup delegation requires the local operator")
    if not CONTAINER_NAME.fullmatch(args.container):
        raise SystemExit("invalid container name")
    info = inspect(args.container)
    container_id = check_container(info)
    if docker("info", "--format", "{{.CgroupVersion}}").strip() != "2":
        raise SystemExit("skill-runner call cgroups need the cgroup v2 unified hierarchy")
    driver = docker("info", "--format", "{{.CgroupDriver}}").strip()
    scope = container_scope(driver, (info.get("HostConfig") or {}).get("CgroupParent"),
                            container_id)
    directory = CGROUP_ROOT / scope
    if not directory.resolve().is_relative_to(CGROUP_ROOT):
        raise SystemExit("invalid cgroup path")
    delegate(directory)
    print(json.dumps({"container": args.container, "cgroup": str(directory)}))


if __name__ == "__main__":
    main()
