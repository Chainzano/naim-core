#!/usr/bin/env python3
"""Review and journal a non-recursive migration of managed runtime parents."""
import argparse
from contextlib import contextmanager
import json
import os
from pathlib import Path
import secrets
import stat


MANAGED = (Path("/var/lib/naim"), Path("/var/lib/naim-node"))


def within(path, root):
    return path == root or root in path.parents


@contextmanager
def directory(path, anchor=Path("/"), operator=None):
    path = Path(path)
    relative = path.relative_to(anchor)
    if any(part in (".", "..") for part in relative.parts):
        raise ValueError("Directory must have an exact absolute path")
    flags = os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC
    descriptor = os.open(anchor, flags)
    try:
        for part in (None, *relative.parts):
            if part is not None:
                child = os.open(part, flags, dir_fd=descriptor)
                os.close(descriptor)
                descriptor = child
            state = os.fstat(descriptor)
            if operator is not None and (state.st_uid != operator or state.st_mode & 0o022):
                raise ValueError("Receipt directory parents must be operator controlled")
        yield descriptor
    finally:
        os.close(descriptor)


def metadata(descriptor):
    state = os.fstat(descriptor)
    return {"device": state.st_dev, "inode": state.st_ino,
            "uid": state.st_uid, "gid": state.st_gid,
            "mode": stat.S_IMODE(state.st_mode)}


def plan(runtime_root, mounts, managed=MANAGED, control_root=Path("/var/lib/naim-node"),
         uid=0, gid=0, anchor=Path("/")):
    roots = [Path(value) for value in managed]
    for root in roots:
        if not root.is_absolute() or root.resolve(strict=True) != root:
            raise ValueError("Managed roots must be existing canonical directories")
    paths = set()
    mappings = []
    for supplied, include_leaf in [(runtime_root, True), (control_root, True),
                                   *((value, False) for value in mounts)]:
        supplied = Path(supplied)
        if not supplied.is_absolute() or ".." in supplied.parts:
            raise ValueError("Runtime paths must be absolute without parent traversal")
        resolved = supplied.resolve(strict=True)
        matching = [root for root in roots if within(resolved, root)]
        if not matching:
            raise ValueError("A resolved runtime path is outside managed storage")
        root = max(matching, key=lambda value: len(value.parts))
        mappings.append({"supplied": str(supplied), "canonical": str(resolved)})
        current = resolved if include_leaf else resolved.parent
        while within(current, root):
            paths.add(current)
            if current == root:
                break
            current = current.parent
    changes = []
    for path in sorted(paths, key=lambda value: (len(value.parts), str(value))):
        with directory(path, anchor) as descriptor:
            before = metadata(descriptor)
        after = dict(before, uid=uid, gid=gid, mode=before["mode"] & ~0o6022)
        if before != after:
            changes.append({"path": str(path), "before": before, "after": after})
    return {"schema": "naim.runtime-parent-migration.v1", "status": "planned", "mappings": mappings,
            "changes": changes}


def persist(receipt, record, *, create=False, uid=0, anchor=Path("/")):
    receipt = Path(receipt)
    with directory(receipt.parent, anchor, operator=uid) as parent:
        encoded = (json.dumps(record, indent=2, ensure_ascii=False) + "\n").encode("utf-8")
        if len(encoded) > 1024 * 1024:
            raise ValueError("Migration receipt exceeds its recovery size limit")
        name = receipt.name if create else receipt.name + ".pending-" + secrets.token_hex(12)
        flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC
        descriptor = os.open(name, flags, 0o600, dir_fd=parent)
        try:
            with os.fdopen(descriptor, "wb") as stream:
                stream.write(encoded)
                stream.flush()
                os.fsync(stream.fileno())
            if not create:
                os.replace(name, receipt.name, src_dir_fd=parent, dst_dir_fd=parent)
            os.fsync(parent)
        except BaseException:
            if not create:
                os.unlink(name, dir_fd=parent)
            raise


def load_receipt(receipt, *, uid=0, anchor=Path("/")):
    receipt = Path(receipt)
    with directory(receipt.parent, anchor, operator=uid) as parent:
        descriptor = os.open(receipt.name, os.O_RDONLY | os.O_NOFOLLOW |
                             os.O_NONBLOCK | os.O_CLOEXEC, dir_fd=parent)
        with os.fdopen(descriptor, "r", encoding="utf-8") as stream:
            state = os.fstat(stream.fileno())
            if (not stat.S_ISREG(state.st_mode) or state.st_uid != uid or
                    state.st_mode & 0o077 or state.st_nlink != 1 or
                    state.st_size > 1024 * 1024):
                raise ValueError("Migration receipt must be a private operator file")
            record = json.load(stream)
    if record.get("schema") != "naim.runtime-parent-migration.v1" or record.get("status") not in (
            "prepared", "applied", "rolled_back"):
        raise ValueError("Unsupported migration receipt")
    if not isinstance(record.get("changes"), list):
        raise ValueError("Invalid migration change list")
    return record


def transition(change, restore=False, anchor=Path("/"), managed=MANAGED):
    path = Path(change["path"])
    if not path.is_absolute() or ".." in path.parts or not any(within(path, root) for root in managed):
        raise ValueError("Migration directory is outside managed storage")
    wanted = change["before" if restore else "after"]
    expected = change["after" if restore else "before"]
    with directory(path, anchor) as descriptor:
        current = metadata(descriptor)
        if current == wanted:
            return
        # An interrupted chown/chmod can leave the original mode with the
        # target owner. The inode still binds recovery to the inspected dir.
        permitted = [expected, dict(expected, uid=wanted["uid"], gid=wanted["gid"])]
        if current not in permitted:
            raise ValueError("Migration directory identity or metadata changed: " + change["path"])
        if (current["uid"], current["gid"]) != (wanted["uid"], wanted["gid"]):
            os.fchown(descriptor, wanted["uid"], wanted["gid"])
        os.fchmod(descriptor, wanted["mode"])
        os.fsync(descriptor)


def apply(record, receipt, *, uid=0, anchor=Path("/"), managed=MANAGED):
    record = dict(record, status="prepared")
    persist(receipt, record, create=True, uid=uid, anchor=anchor)
    for change in record["changes"]:
        transition(change, anchor=anchor, managed=managed)
    record["status"] = "applied"
    persist(receipt, record, uid=uid, anchor=anchor)
    return record


def rollback(receipt, *, uid=0, anchor=Path("/"), managed=MANAGED):
    record = load_receipt(receipt, uid=uid, anchor=anchor)
    if record["status"] == "rolled_back":
        return record
    for change in reversed(record["changes"]):
        transition(change, restore=True, anchor=anchor, managed=managed)
    record["status"] = "rolled_back"
    persist(receipt, record, uid=uid, anchor=anchor)
    return record


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runtime-root")
    parser.add_argument("--model-mount", action="append", default=[])
    parser.add_argument("--apply", action="store_true")
    parser.add_argument("--receipt")
    parser.add_argument("--rollback")
    args = parser.parse_args()
    if args.rollback:
        if args.apply or args.runtime_root or args.model_mount or args.receipt:
            parser.error("Rollback takes only its existing receipt")
    elif not args.runtime_root or (args.apply and not args.receipt):
        parser.error("Supply --runtime-root and --receipt for apply")
    if (args.apply or args.rollback) and os.geteuid() != 0:
        parser.error("Metadata changes require the local operator")
    if args.rollback:
        result = rollback(args.rollback)
    else:
        result = plan(args.runtime_root, args.model_mount)
        if args.apply:
            result = apply(result, args.receipt)
    print(json.dumps(result, indent=2, ensure_ascii=False))


if __name__ == "__main__":
    main()
