"""Seccomp filter of the skill program process.

The service builds the filter once with libseccomp (`python3-seccomp` of the
system Python, outside the virtual environment of the skill libraries) and
gives it to bubblewrap with `--seccomp FD`. Bubblewrap loads it right before
it starts the program, so its own namespace and mount setup is not limited.
Every listed system call returns EPERM; all other calls are allowed.
`clone3` returns ENOSYS: the C library then uses `clone`, whose flags the
filter can check.
"""

from __future__ import annotations

import errno
import os
import subprocess

DENIED = (
    "unshare", "setns", "mount", "umount2", "pivot_root", "chroot",
    "ptrace", "process_vm_readv", "process_vm_writev", "bpf", "keyctl",
    "add_key", "request_key", "perf_event_open", "userfaultfd", "kexec_load",
    "kexec_file_load", "init_module", "finit_module", "delete_module",
    "open_by_handle_at", "name_to_handle_at", "swapon", "swapoff", "reboot",
    "acct", "quotactl", "mknod", "mknodat", "io_uring_setup",
    "io_uring_enter", "io_uring_register",
    # The new mount API and file descriptors of other processes.
    "fsopen", "fsconfig", "fsmount", "move_mount", "open_tree", "fspick",
    "mount_setattr", "pidfd_getfd",
)
# CLONE_NEWNS, CLONE_NEWCGROUP, CLONE_NEWUTS, CLONE_NEWIPC, CLONE_NEWUSER,
# CLONE_NEWPID, CLONE_NEWNET.
NAMESPACE_FLAGS = (0x00020000, 0x02000000, 0x04000000, 0x08000000,
                   0x10000000, 0x20000000, 0x40000000)


SYSTEM_PYTHON = "/usr/bin/python3"
# Architectures of the exported filters (`naim_skill_runner seccomp`).
ARCHITECTURES = {"x86_64": "X86_64", "aarch64": "AARCH64"}
EXPORT = """
import errno, seccomp, sys
rules = seccomp.SyscallFilter(defaction=seccomp.ALLOW)
arch = {arch!r}
# The tokens are signed in seccomp.Arch and unsigned from system_arch().
if arch and seccomp.system_arch() & 0xFFFFFFFF \\
        != getattr(seccomp.Arch, arch) & 0xFFFFFFFF:
    rules.add_arch(getattr(seccomp.Arch, arch))
    rules.remove_arch(seccomp.Arch.NATIVE)
for name in {denied!r}:
    rules.add_rule(seccomp.ERRNO(errno.EPERM), name)
for flag in {flags!r}:
    rules.add_rule(seccomp.ERRNO(errno.EPERM), "clone",
                   seccomp.Arg(0, seccomp.MASKED_EQ, flag, flag))
rules.add_rule(seccomp.ERRNO(errno.ENOSYS), "clone3")
rules.export_bpf(sys.stdout)
"""


def build_filter(python: str = SYSTEM_PYTHON, arch: str = "") -> bytes:
    """Return the BPF program of the filter.

    `arch` (a key of ARCHITECTURES) builds the filter of another
    architecture; empty is the architecture of this host. A client has no
    libseccomp: the build exports one file per architecture and the client
    launcher loads it. Raises OSError or subprocess.CalledProcessError when
    the system Python or its libseccomp bindings are not available.
    """
    if arch and arch not in ARCHITECTURES:
        raise ValueError(f"Unknown architecture {arch}")
    code = EXPORT.format(denied=DENIED, flags=NAMESPACE_FLAGS,
                         arch=ARCHITECTURES.get(arch, ""))
    result = subprocess.run([python, "-I", "-c", code], check=True,
                            capture_output=True, timeout=30, env={})
    if not result.stdout or len(result.stdout) % 8:
        raise OSError(errno.EINVAL, "libseccomp returned no BPF program")
    return result.stdout


def filter_fd(program: bytes) -> int:
    """Return a file descriptor at the start of a private copy of `program`."""
    descriptor = os.memfd_create("naim-skill-seccomp", os.MFD_CLOEXEC)
    try:
        view = memoryview(program)
        while view:
            view = view[os.write(descriptor, view):]
        os.lseek(descriptor, 0, os.SEEK_SET)
    except OSError:
        os.close(descriptor)
        raise
    return descriptor
