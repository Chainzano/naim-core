#!/bin/sh
# Start the skill runner in its own user, mount and cgroup namespaces. The
# service is root only in the new user namespace (the container user outside),
# so it can mount a new cgroup2 file system at /run/naim-cgroup. Docker mounts
# /sys/fs/cgroup read-only. The root of the new mount is the cgroup of the
# container, which hostd delegates to the container user. See cgroups.py.
# Without these namespaces (for example in a test container with the default
# seccomp profile) the service starts without call cgroups.
#
# tini is PID 1 of the container and the parent of the service. A stop of a
# call (group kill, cgroup.kill or a group OOM kill) can end the outer
# bubblewrap before the sandbox PID 1. The kernel then gives the sandbox PID 1
# to the nearest child reaper. The service waits only for its own children,
# so as PID 1 it kept each such process as a zombie. tini waits for every
# process that it gets. `-s` makes it the child reaper also when it is not
# PID 1 (for example in a test).
set -eu
if unshare --user --map-root-user --mount --cgroup true 2>/dev/null; then
  exec unshare --user --map-root-user --mount --cgroup -- tini -s -- "$@"
fi
echo "naim-skill-runner: no namespaces for call cgroups" >&2
exec tini -s -- "$@"
