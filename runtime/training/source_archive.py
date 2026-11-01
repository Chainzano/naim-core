"""Expand one checked source archive before dataset preparation, without a GPU."""
from contextlib import contextmanager
from fnmatch import fnmatchcase
from pathlib import Path, PureWindowsPath
import shutil
import stat
import tarfile
import time
import zipfile

from artifact_transfer import safe_relative, verify
from executor_sdk import artifact, emit, stopped


def archive_path(name):
    # Reject paths that could escape after transfer to another operating system.
    if "\\" in name or "\x00" in name or PureWindowsPath(name).drive:
        raise ValueError("archive paths must be relative and contained")
    return safe_relative(name)


@contextmanager
def open_archive(path, skip_tar_links=False):
    if zipfile.is_zipfile(path):
        with zipfile.ZipFile(path) as source:
            def entries():
                for item in source.infolist():
                    mode = stat.S_IFMT(item.external_attr >> 16)
                    directory = item.is_dir()
                    if item.flag_bits & 1 or mode not in {0, stat.S_IFDIR if directory else stat.S_IFREG}:
                        raise ValueError("archives must contain unencrypted regular files and directories")
                    yield item.filename, directory, item.file_size, item
            yield entries(), lambda item: source.open(item, "r")
    else:
        with tarfile.open(path, "r:*") as source:
            def entries():
                for item in source:
                    if skip_tar_links and (item.issym() or item.islnk()):
                        archive_path(item.name)
                        archive_path(item.linkname)
                        yield item.name, False, 0, item
                        continue
                    if not (item.isfile() or item.isdir()) or item.size < 0:
                        raise ValueError("archives must contain regular files and directories")
                    yield item.name, item.isdir(), item.size, item
            yield entries(), source.extractfile


def unpack(value, output_root):
    source = verify(value["inputs"]["dataset"])
    if len(source["files"]) != 1:
        raise ValueError("select exactly one source archive for the unpack action")
    root = Path(source["path"])
    entry = source["files"][0]
    path = root / safe_relative(entry["path"]) if root.is_dir() else root
    before = path.stat()
    params = value["parameters"]
    member_root = archive_path(params.get("member_root", ""))
    patterns = params.get("member_patterns", ["*"])
    if not isinstance(patterns, list) or not 1 <= len(patterns) <= 64 or any(
            not isinstance(pattern, str) or not pattern.strip() or len(pattern) > 1024 for pattern in patterns):
        raise ValueError("Set 1 to 64 nonempty file patterns, each at most 1024 characters.")
    limit = int(params.get("max_expanded_gib", 100) * 1024**3)
    entry_limit = params.get("max_entries", 1000000)
    if isinstance(entry_limit, bool) or not isinstance(entry_limit, int) or not 1 <= entry_limit <= 10000000:
        raise ValueError("archive entry limit must be an integer from one through ten million")
    target = Path(output_root) / "unpacked"
    skip_tar_links = params.get("skip_tar_links", False)
    if not isinstance(skip_tar_links, bool):
        raise ValueError("skip tar links must be a boolean")
    chosen, names, total, skipped_links = [], {}, 0, 0
    next_update = 0
    with open_archive(path, skip_tar_links) as (entries, reader):
        # Inspect every header before writing, including unselected directories.
        for name, directory, size, item in entries:
            if stopped(): raise InterruptedError("archive expansion stopped")
            relative = archive_path(name)
            if relative in names or (not relative.parts and not directory):
                raise ValueError("archive member paths must be unique")
            names[relative] = directory
            if len(names) > entry_limit:
                raise ValueError("the source archive contains too many entries")
            if isinstance(item, tarfile.TarInfo) and (item.issym() or item.islnk()):
                skipped_links += 1
                continue
            if not directory and (relative == member_root or member_root in relative.parents):
                selected = relative.relative_to(member_root)
                if not selected.parts:
                    raise ValueError("select a directory in the archive, not one file")
                if not any(fnmatchcase(selected.as_posix(), pattern) for pattern in patterns):
                    continue
                total += size
                if total > limit:
                    raise ValueError("expanded files exceed the configured archive size limit")
                chosen.append((selected, size, item))
        if any(names.get(parent) is False for name in names for parent in name.parents):
            raise ValueError("an archive file conflicts with another member directory")
        if not chosen:
            raise ValueError("the selected archive directory is missing or empty")
        if total + 1024**3 > shutil.disk_usage(output_root).free:
            raise ValueError("the storage node needs more free space for expanded files and a 1 GiB reserve")
        target.mkdir()
        written, count = 0, 0
        for relative, expected, item in chosen:
            destination = target / relative
            destination.parent.mkdir(parents=True, exist_ok=True)
            copied = 0
            with reader(item) as stream, destination.open("xb") as writer:
                while block := stream.read(8 * 1024 * 1024):
                    if stopped(): raise InterruptedError("archive expansion stopped")
                    copied += len(block)
                    if copied > expected:
                        raise ValueError("archive member size changed during expansion")
                    writer.write(block); written += len(block)
                    if time.monotonic() >= next_update:
                        emit("metrics", phase="unpacking-source", prepared_files=count,
                             total_files=len(chosen), expanded_bytes=written, total_bytes=total)
                        next_update = time.monotonic() + 1
            if copied != expected:
                raise ValueError("archive member is incomplete")
            count += 1
    after = path.stat()
    if (before.st_size, before.st_mtime_ns, before.st_ctime_ns, before.st_ino) != (after.st_size, after.st_mtime_ns, after.st_ctime_ns, after.st_ino):
        raise ValueError("the source archive changed during expansion")
    return artifact("dataset", target, provenance={**source.get("provenance", {}),
        "source_artifact_id": source["sha256"], "archive_sha256": entry["sha256"],
        "member_root": member_root.as_posix(), "member_patterns": patterns, "skipped_tar_links": skipped_links})
