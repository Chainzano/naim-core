#!/bin/sh
# Start the skill runner in its own user, mount and cgroup namespaces. The
# service is root only in the new user namespace (the container user outside),
# so it can mount a new cgroup2 file system at /run/naim-cgroup. Docker mounts
# /sys/fs/cgroup read-only. The root of the new mount is the cgroup of the
# container, which hostd delegates to the container user. See cgroups.py.
# Without these namespaces (for example in a test container with the default
# seccomp profile) the service starts without call cgroups.
set -eu
if unshare --user --map-root-user --mount --cgroup true 2>/dev/null; then
  exec unshare --user --map-root-user --mount --cgroup -- "$@"
fi
echo "naim-skill-runner: no namespaces for call cgroups" >&2
exec "$@"
