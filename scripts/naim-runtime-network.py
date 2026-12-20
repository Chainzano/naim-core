#!/usr/bin/env python3
"""Manage an exact private Docker bridge and its own host-input guard.

The operator installs this program at a fixed root-controlled path. It has no
model request endpoint. The caller is trusted hostd, in the host network namespace.
"""
from __future__ import annotations

import argparse
from contextlib import contextmanager
import fcntl
import hashlib
import ipaddress
import json
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
import tempfile

DOCKER = ["/usr/bin/docker", "--host", "unix:///var/run/docker.sock"]
NFT = "/usr/sbin/nft"
FINDMNT = "/usr/bin/findmnt"
# The records and the guard rules must survive a host restart: nft tables do
# not, and Docker starts the containers of these networks at boot.
STATE = Path("/var/lib/naim-node/runtime-networks")
LEGACY_STATE = Path("/run/naim/runtime-networks")
PURPOSE_LABEL = "io.naim.model-boundary-purpose"
CONTROL_ROOT = Path("/var/lib/naim-node/model-runtime-control")
DATA_ROOT = Path("/var/lib/naim-node/model-runtime-data")
ENVIRONMENT = {"PATH": "/usr/sbin:/usr/bin:/sbin:/bin", "HOME": "/nonexistent", "LANG": "C"}


def run(args, **kwargs):
    return subprocess.run(args, check=True, capture_output=True, text=True,
                          env=ENVIRONMENT, close_fds=True, **kwargs)


def network_guard(network, controller_host=None, controller_port=None, purpose="serving", for_removal=False):
    if (network.get("Driver") != "bridge" or not network.get("Internal") or
            network.get("EnableIPv6") or not re.fullmatch("[a-f0-9]{64}", network.get("Id", ""))):
        raise ValueError("runtime mesh must be an internal IPv4 Docker bridge")
    suffixes = {"serving": "private-mesh-v1", "control": "control-mesh-v1",
                "voice-model": "voice-model-private-mesh-v1",
                "inference-model": "inference-model-private-mesh-v1"}
    if purpose not in suffixes or not re.fullmatch(
            r"naim-[a-zA-Z0-9_-]+-" + suffixes[purpose], network["Name"]):
        raise ValueError("unmanaged runtime network")
    bridge = network.get("Options", {}).get("com.docker.network.bridge.name", "br-" + network["Id"][:12])
    if not re.fullmatch(r"[a-zA-Z0-9_-]{1,15}", bridge):
        raise ValueError("invalid bridge interface")
    # A recreated network of the same name has a distinct guard identity.
    table = "naim_rt_" + network["Id"]
    controller_rule = controller_exception(network, bridge, controller_host, controller_port) if purpose == "control" and not for_removal else ""
    rules = (f"table inet {table} {{\n"
             "  chain host_input {\n"
             "    type filter hook input priority -20; policy accept;\n"
             f'    iifname "{bridge}" ct direction reply ct state established,related accept\n'
             + controller_rule + f'    iifname "{bridge}" drop\n'
             "  }\n}\n")
    return table, rules


def controller_exception(network, bridge, host, port):
    if host == "host-gateway":
        gateways = [row["Gateway"] for row in network.get("IPAM", {}).get("Config", []) if "Gateway" in row]
        if len(gateways) != 1:
            raise ValueError("runtime mesh must have one management gateway")
        host = gateways[0]
    address = ipaddress.ip_address(host)
    if type(port) is not int or not 1 <= port <= 65535:
        raise ValueError("invalid controller port")
    subnets = [ipaddress.ip_network(row["Subnet"]) for row in network.get("IPAM", {}).get("Config", []) if "Subnet" in row]
    if address.is_loopback or not any(address in subnet for subnet in subnets):
        raise ValueError("remote controller requires a management relay")
    family = "ip6" if address.version == 6 else "ip"
    return f'    iifname "{bridge}" {family} daddr {address} tcp dport {port} accept\n'


def _under(path, root):
    return path == root or root in path.parents


def physical_path(path, mounts):
    matches = [row for row in mounts if _under(path, Path(row["target"]))]
    if not matches:
        raise ValueError("mount source has no authoritative filesystem mapping")
    depth = max(len(Path(item["target"]).parts) for item in matches)
    nearest = [item for item in matches if len(Path(item["target"]).parts) == depth]
    if len({(item["target"], item["fsroot"], item["maj:min"]) for item in nearest}) != 1:
        raise ValueError("mount source has ambiguous filesystem mappings")
    row = nearest[0]
    relative = path.relative_to(Path(row["target"]))
    return row["maj:min"], Path(row["fsroot"]) / relative


def admit_mount(path, component, plane, mounts, model_uid=10003):
    path = Path(path)
    if not path.is_absolute() or any(part in (".", "..") for part in path.parts):
        raise ValueError("voice mount must be an absolute admitted path")
    protected = [Path(value) for value in (
        "/proc", "/sys", "/dev", "/run", "/var/run", "/etc", "/root", "/home",
        "/var/lib/naim-node/controller.sqlite", "/var/lib/naim-node/hostd-state",
        "/var/lib/naim-node/keys", "/var/lib/naim/egress")]
    if path == Path("/") or any(_under(path, root) or _under(root, path) for root in protected):
        if component != "gateway" or path != Path("/etc/naim/voice-maker") / plane / "active":
            raise ValueError("voice mount names protected host state")
    if component == "gateway" and path != Path("/etc/naim/voice-maker") / plane / "active":
        raise ValueError("gateway may mount only its admitted key directory")
    directory = os.open("/", os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    try:
        for index, part in enumerate(path.parts[1:]):
            final = index == len(path.parts) - 2
            flags = os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK
            if not final:
                flags |= os.O_DIRECTORY
            child = os.open(part, flags, dir_fd=directory)
            state = os.fstat(child)
            if not (stat.S_ISDIR(state.st_mode) or (final and stat.S_ISREG(state.st_mode))):
                os.close(child)
                raise ValueError("voice mount is not a regular file or directory")
            if final and component == "model" and (state.st_uid not in (0, model_uid) or state.st_mode & 0o002 or
                    (state.st_mode & 0o020 and state.st_gid not in (0, model_uid))):
                os.close(child)
                raise ValueError("model mount is not a private managed data directory")
            if (not final or component == "gateway") and (state.st_uid != 0 or state.st_mode & 0o002 or
                    (state.st_mode & 0o020 and state.st_gid != 0)):
                os.close(child)
                raise ValueError("voice mount parent is not operator controlled")
            os.close(directory)
            directory = child
        # findmnt maps bind aliases to the same filesystem/root pair. Lexical
        # normalization alone cannot distinguish an alias of /run or /proc.
        source_device, source_root = physical_path(path, mounts)
        opened = os.fstat(directory)
        if source_device != str(os.major(opened.st_dev)) + ":" + str(os.minor(opened.st_dev)):
            raise ValueError("mount source changed its filesystem during admission")
        host_device, host_root = physical_path(Path("/"), mounts)
        if (source_device, source_root) == (host_device, host_root):
            raise ValueError("voice mount aliases the host root")
        for root in protected:
            if component == "gateway" and root == Path("/etc"):
                continue
            device, physical = physical_path(root, mounts)
            if source_device == device and (_under(source_root, physical) or _under(physical, source_root)):
                raise ValueError("voice mount aliases protected host state")
        # Docker bind mounts include nested mounts. Admit the whole visible
        # mount tree, not only the source root. Only trusted host root can
        # change that topology; model components have no host mount authority.
        for row in mounts:
            target = Path(row["target"])
            if target == path or not _under(target, path):
                continue
            if component == "gateway":
                raise ValueError("gateway key directory has a nested mount")
            nested_device, nested_root = physical_path(target, mounts)
            for root in protected:
                device, physical = physical_path(root, mounts)
                if nested_device == device and (_under(nested_root, physical) or _under(physical, nested_root)):
                    raise ValueError("voice mount contains a protected nested mount")
    finally:
        os.close(directory)



def prepare_private_data_mount(path, uid):
    """Admit a dedicated role-private tree; never follow links or copy data."""
    parent = os.open("/", os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    try:
        for part in Path(path).parts[1:]:
            child = os.open(part, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC,
                            dir_fd=parent)
            os.close(parent)
            parent = child
        state = os.fstat(parent)
        if state.st_uid == uid and state.st_gid == uid and state.st_mode & 0o077 == 0:
            # Admission checked the physical mount tree. Model code cannot
            # add host mounts or key paths; do not rescan unchanged caches.
            return
        for _name, _directories, files, directory in os.fwalk(
                ".", topdown=False, follow_symlinks=False, dir_fd=parent):
            for name in files:
                state = os.stat(name, dir_fd=directory, follow_symlinks=False)
                if stat.S_ISLNK(state.st_mode):
                    continue
                if not stat.S_ISREG(state.st_mode):
                    raise ValueError("role-private data contains a special file")
                child = os.open(name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC,
                                dir_fd=directory)
                try:
                    current = os.fstat(child)
                    if (not stat.S_ISREG(current.st_mode) or current.st_uid not in (0, uid) or
                            current.st_nlink != 1):
                        raise ValueError("role-private data has foreign ownership or a hardlink")
                    os.fchown(child, uid, uid)
                finally:
                    os.close(child)
            if os.fstat(directory).st_uid not in (0, uid):
                raise ValueError("role-private data has foreign directory ownership")
            os.fchown(directory, uid, uid)
            os.fchmod(directory, 0o700)
    finally:
        os.close(parent)



def _open_directory(path, create=False, operator_only=False):
    descriptor = os.open("/", os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    try:
        for part in Path(path).parts[1:]:
            if part in (".", ".."):
                raise ValueError("invalid model metadata path")
            if create:
                try:
                    os.mkdir(part, 0o755, dir_fd=descriptor)
                except FileExistsError:
                    pass
            child = os.open(part, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC,
                            dir_fd=descriptor)
            state = os.fstat(child)
            if operator_only and (state.st_uid != 0 or state.st_mode & 0o002 or
                                  (state.st_mode & 0o020 and state.st_gid != 0)):
                os.close(child)
                raise ValueError("operator model control ancestry is not trusted")
            os.close(descriptor)
            descriptor = child
        return descriptor
    except BaseException:
        os.close(descriptor)
        raise


def _write_model_metadata(directory, name, data):
    try:
        existing = os.open(name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC,
                           dir_fd=directory)
    except (FileNotFoundError, OSError):
        existing = None
    if existing is not None:
        with os.fdopen(existing, "rb") as stream:
            state = os.fstat(stream.fileno())
            if (stat.S_ISREG(state.st_mode) and state.st_uid == 10004 and state.st_nlink == 1 and
                    state.st_mode & 0o077 == 0 and state.st_size == len(data) and stream.read(len(data) + 1) == data):
                return
    temporary = ".seed-" + os.urandom(16).hex()
    file = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC,
                   0o600, dir_fd=directory)
    try:
        with os.fdopen(file, "wb") as output:
            output.write(data)
            output.flush()
            os.fchown(output.fileno(), 10004, 10004)
            os.fsync(output.fileno())
        os.replace(temporary, name, src_dir_fd=directory, dst_dir_fd=directory)
        os.fsync(directory)
    finally:
        try:
            os.unlink(temporary, dir_fd=directory)
        except FileNotFoundError:
            pass


def prepare_model_data_root(path, plane):
    path = Path(path)
    if not _under(path, DATA_ROOT):
        return
    relative = path.relative_to(DATA_ROOT)
    if (len(relative.parts) != 2 or relative.parts[0] != plane or
            not re.fullmatch(r"[a-zA-Z0-9_-]+", relative.parts[1])):
        raise ValueError("model data path is not an exact planned instance root")
    parent = _open_directory(path.parent, create=True, operator_only=True)
    try:
        try:
            os.mkdir(path.name, 0o700, dir_fd=parent)
        except FileExistsError:
            pass
    finally:
        os.close(parent)


def seed_model_control(row, plane, admitted):
    if set(row) != {"target_root", "active_model_json", "runtime_configs"}:
        raise ValueError("invalid trusted model metadata seed")
    target = Path(row["target_root"])
    if (target != CONTROL_ROOT / plane or not isinstance(row["active_model_json"], str) or
            not isinstance(row["runtime_configs"], dict)):
        raise ValueError("model metadata seed has an invalid fixed root")
    if not any(item == {"component": "model", "path": str(target), "read_only": False}
               for item in admitted):
        raise ValueError("model metadata seed has no exact planned private mount")
    # This root is independent of the legacy user-owned shared disk. No shared
    # snapshot or model-writable registry is input to model startup authority.
    parent = _open_directory(CONTROL_ROOT, create=True, operator_only=True)
    try:
        state = os.fstat(parent)
        if state.st_uid != 0 or state.st_mode & 0o022:
            raise ValueError("operator model control parent is not private")
        try:
            os.mkdir(plane, 0o700, dir_fd=parent)
        except FileExistsError:
            pass
    finally:
        os.close(parent)
    current_mounts = json.loads(run([FINDMNT, "--json", "--list", "--output", "TARGET,FSROOT,MAJ:MIN"]).stdout)["filesystems"]
    admit_mount(str(target), "model", plane, current_mounts, 10004)
    directory = _open_directory(target)
    active_fields = set("version plane_name model_id source_model_id served_model_name local_model_path "
                        "cached_local_model_path cached_runtime_model_path runtime_model_path llama_args "
                        "turboquant_enabled active_cache_type_k active_cache_type_v tensor_parallel_size "
                        "pipeline_parallel_size required_gpu_slots available_gpu_slots gpu_memory_utilization "
                        "runtime_profile primary_infer_node llama_port".split())
    try:
        if row["active_model_json"]:
            active = json.loads(row["active_model_json"])
            if (not isinstance(active, dict) or set(active) - active_fields or
                    active.get("plane_name") != plane or not active.get("model_id") or
                    not active.get("runtime_model_path")):
                raise ValueError("trusted active model metadata is invalid")
            _write_model_metadata(directory, "active-model.json", (json.dumps(active) + "\n").encode())
        elif row["runtime_configs"]:
            raise ValueError("the current trusted bootstrap receipt is required")
        else:
            try:
                os.unlink("active-model.json", dir_fd=directory)
            except FileNotFoundError:
                pass
        # A registry written by model code must never become a host/controller
        # target source. Recreate only its empty model-private working state.
        registry = {"version": 1, "plane_name": plane, "entries": []}
        _write_model_metadata(directory, "model-cache-registry.json", (json.dumps(registry) + "\n").encode())
        for instance, config in row["runtime_configs"].items():
            if not re.fullmatch(r"[a-zA-Z0-9_-]+", instance) or not isinstance(config, str):
                raise ValueError("invalid trusted inference instance metadata")
            value = json.loads(config)
            if value.get("plane", {}).get("name") != plane:
                raise ValueError("trusted runtime config has a foreign plane")
            child = _open_directory(target / "infer" / instance, create=True)
            try:
                _write_model_metadata(child, "infer-runtime.json", config.encode())
                os.fchown(child, 10004, 10004)
                os.fchmod(child, 0o700)
            finally:
                os.close(child)
    finally:
        os.close(directory)


def inspect_network(identifier):
    return json.loads(run(DOCKER + ["network", "inspect", identifier]).stdout)[0]


def record_path(name, root=None):
    return (root or STATE) / (hashlib.sha256(name.encode()).hexdigest() + ".json")


def rules_path(name):
    return record_path(name).with_suffix(".nft")


@contextmanager
def admission_lock(name):
    STATE.mkdir(mode=0o700, parents=True, exist_ok=True)
    directory = os.open("/", os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    try:
        for part in STATE.parts[1:]:
            child = os.open(part, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC,
                            dir_fd=directory)
            state = os.fstat(child)
            if state.st_uid != 0 or state.st_mode & 0o022:
                os.close(child)
                raise ValueError("runtime guard state is not operator controlled")
            os.close(directory)
            directory = child
        lock = os.open(record_path(name).name + ".lock", os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW | os.O_CLOEXEC,
                       0o600, dir_fd=directory)
        with os.fdopen(lock, "r+") as stream:
            state = os.fstat(stream.fileno())
            if not stat.S_ISREG(state.st_mode) or state.st_uid != 0 or state.st_mode & 0o077:
                raise ValueError("runtime guard lock is not private")
            fcntl.flock(stream, fcntl.LOCK_EX)
            yield
    finally:
        os.close(directory)


def read_record(name):
    descriptor = None
    for root in (STATE, LEGACY_STATE):
        try:
            descriptor = os.open(record_path(name, root), os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK)
            break
        except FileNotFoundError:
            continue
    if descriptor is None:
        return None
    with os.fdopen(descriptor) as stream:
        state = os.fstat(stream.fileno())
        if not stat.S_ISREG(state.st_mode) or state.st_uid != 0 or state.st_mode & 0o077 or state.st_size > 4096:
            raise ValueError("runtime guard admission is not private")
        row = json.load(stream)
    if (set(row) != {"id", "name", "purpose"} or row["name"] != name or
            not re.fullmatch("[a-f0-9]{64}", row["id"])):
        raise ValueError("runtime guard admission is invalid")
    return row


def read_record_or_none(name):
    """Read a record that the caller writes again. It is no proof, so a damaged one is as none."""
    try:
        return read_record(name)
    except (OSError, ValueError, TypeError) as error:
        print(f"runtime guard record of {name} is not usable: {error}", file=sys.stderr)
        return None


def write_private_file(destination, text):
    descriptor, temporary = tempfile.mkstemp(dir=STATE, prefix=".pending-")
    try:
        with os.fdopen(descriptor, "w") as stream:
            stream.write(text)
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(temporary, destination)
    finally:
        if os.path.exists(temporary):
            os.unlink(temporary)


def store_record(network, purpose):
    write_private_file(record_path(network["Name"]),
                       json.dumps({"id": network["Id"], "name": network["Name"], "purpose": purpose}))


def store_rules(name, rules):
    write_private_file(rules_path(name), rules)


def forget_network(name):
    for path in (record_path(name), rules_path(name), record_path(name, LEGACY_STATE)):
        path.unlink(missing_ok=True)


# The only shape that network_guard makes: one table with one input chain on one bridge.
GUARD_RULES = re.compile(
    r"table inet (?P<table>naim_rt_[a-f0-9]{64}) \{\n"
    r"  chain host_input \{\n"
    r"    type filter hook input priority -20; policy accept;\n"
    r'    iifname "(?P<bridge>[a-zA-Z0-9_-]{1,15})" ct direction reply ct state established,related accept\n'
    r'(?:    iifname "(?P=bridge)" ip6? daddr [0-9a-fA-F.:]+ tcp dport [0-9]{1,5} accept\n)?'
    r'    iifname "(?P=bridge)" drop\n'
    r"  \}\n\}\n")


def read_rules(name, table):
    """Read the stored guard of a record. It must be private and have the exact guard shape."""
    try:
        descriptor = os.open(rules_path(name), os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK)
    except FileNotFoundError:
        return None
    with os.fdopen(descriptor) as stream:
        state = os.fstat(stream.fileno())
        if not stat.S_ISREG(state.st_mode) or state.st_uid != 0 or state.st_mode & 0o077 or state.st_size > 4096:
            raise ValueError("runtime guard rules are not private")
        rules = stream.read()
    match = GUARD_RULES.fullmatch(rules)
    if match is None or match["table"] != table:
        raise ValueError("runtime guard rules do not match their record")
    return rules


def restore_stored_guards(result):
    """Install the stored guards that a host restart removed. It needs no Docker."""
    for path in sorted(STATE.glob("*.json")) if STATE.is_dir() else []:
        try:
            with open(path, encoding="utf-8") as stream:
                name = json.load(stream).get("name", "")
            if not isinstance(name, str) or record_path(name) != path:
                raise ValueError("runtime guard record has a wrong name")
            with admission_lock(name):
                row = read_record(name)
                if row is None:
                    continue  # The network was removed after the directory scan.
                table = "naim_rt_" + row["id"]
                rules = read_rules(name, table)
                if rules is None or has_table(table):
                    continue
                run([NFT, "-f", "-"], input=rules)
                result["restored"] += 1
        except (OSError, ValueError, KeyError, TypeError, subprocess.CalledProcessError) as error:
            result["failed"] += 1
            print(f"runtime guard restore failed for {path.name}: {error}", file=sys.stderr)


def guard_docker_networks(result):
    """Give a guard to each model network of Docker that has no stored rules for its ID.

    Networks made before the guard rules were stored lose their guard at a host restart. The same
    is true for a network that was made again: its record names the old network. A control mesh
    needs its controller address, so it gets its guard at the next plane start.
    """
    names = run(DOCKER + ["network", "ls", "--filter", "label=" + PURPOSE_LABEL,
                          "--format", "{{.Name}}"]).stdout.split()
    for name in names:
        try:
            with admission_lock(name):
                network = inspect_network(name)
                purpose = (network.get("Labels") or {}).get(PURPOSE_LABEL, "")
                control = purpose == "control"
                table, rules = network_guard(network, purpose=purpose, for_removal=control)
                # The guard comes first: a wrong record must not leave the network open.
                if not control and not has_table(table):
                    run([NFT, "-f", "-"], input=rules)
                    result["restored"] += 1
                previous = read_record_or_none(name)
                made_again = previous is not None and previous["id"] != network["Id"]
                if rules_path(name).exists() and previous and not made_again:
                    continue
                if control:
                    result["missing_rules"] += 1
                if made_again:
                    remove_deleted_guard(previous["id"])
                    rules_path(name).unlink(missing_ok=True)
                if made_again or not control or os.path.lexists(record_path(name)):
                    store_record(network, purpose)
                if not control:
                    store_rules(name, rules)
        except (OSError, ValueError, KeyError, TypeError, IndexError, json.JSONDecodeError,
                subprocess.CalledProcessError) as error:
            result["failed"] += 1
            print(f"runtime guard restore failed for {name}: {error}", file=sys.stderr)


def restore_guards(from_docker=False):
    """Install again the guards that a host restart removed."""
    result = {"restored": 0, "failed": 0, "missing_rules": 0}
    restore_stored_guards(result)
    if from_docker:
        guard_docker_networks(result)
    print(json.dumps(result))
    return result["failed"] == 0


def network_exists(identifier):
    return bool(run(DOCKER + ["network", "ls", "--no-trunc", "--filter", "id=" + identifier,
                              "--format", "{{.ID}}" ]).stdout.strip())


def has_table(table):
    rows = json.loads(run([NFT, "--json", "list", "tables"]).stdout)["nftables"]
    return any(row.get("table", {}).get("family") == "inet" and
               row.get("table", {}).get("name") == table for row in rows)


def remove_deleted_guard(identifier):
    if network_exists(identifier):
        raise ValueError("runtime network survived deletion")
    table = "naim_rt_" + identifier
    if has_table(table):
        run([NFT, "delete", "table", "inet", table])


def remove_network(network, purpose, expected_id):
    if network["Id"] != expected_id:
        raise ValueError("runtime network identity changed")
    network_guard(network, purpose=purpose, for_removal=True)
    if network.get("Containers"):
        raise ValueError("cannot remove an active runtime network")
    # Docker atomically rejects a network with a newly attached endpoint.
    # Never remove its guard unless deletion of this exact ID succeeds.
    run(DOCKER + ["network", "rm", expected_id])
    remove_deleted_guard(expected_id)
    forget_network(network["Name"])


def recover_record(identifier, args):
    """Restore the record of a model network after a hostd replacement.

    The records are in the hostd container, but Docker keeps the network and the
    host kernel keeps its guard. Only root can make a guard, and its name has the
    full network ID. Thus the guard and the label prove that hostd made this network.
    """
    network = inspect_network(identifier)
    table, _ = network_guard(network, purpose=args.purpose, for_removal=True)
    if (network["Name"] != args.network or
            (network.get("Labels") or {}).get(PURPOSE_LABEL) != args.purpose or
            not has_table(table)):
        raise ValueError("runtime network has no operator admission")
    # A crash during the removal can then use the record to remove the guard.
    store_record(network, args.purpose)
    return {"id": network["Id"], "name": network["Name"], "purpose": args.purpose}


def validate_model_arguments(args):
    if (args.purpose not in ("voice-model", "inference-model") or not args.plane or
            not re.fullmatch(r"[a-zA-Z0-9_-]+", args.plane) or
            args.network != "naim-" + args.plane + "-" + args.purpose + "-private-mesh-v1"):
        raise ValueError("model state needs the exact typed plane network")


def prepare_model_state(args):
    seeds = json.loads(args.control_seeds_json)
    if args.purpose != "inference-model" and seeds:
        raise ValueError("only the trusted inference plan can seed model metadata")
    admitted = json.loads(args.mounts_json)
    if (not isinstance(admitted, list) or not isinstance(seeds, list) or
            any(not isinstance(row, dict) or set(row) != {"component", "path", "read_only"} or
                row["component"] not in ("gateway", "model") or not isinstance(row["path"], str) or
                type(row["read_only"]) is not bool for row in admitted)):
        raise ValueError("invalid typed model state plan")
    for seed in seeds:
        seed_model_control(seed, args.plane, admitted)
    mounts = json.loads(run([FINDMNT, "--json", "--list", "--output", "TARGET,FSROOT,MAJ:MIN"]).stdout)["filesystems"]
    uid = 10004 if args.purpose == "inference-model" else 10003
    for row in admitted:
        if (set(row) != {"component", "path", "read_only"} or
                row["component"] not in ("gateway", "model") or type(row["read_only"]) is not bool):
            raise ValueError("invalid model mount admission")
        if row["component"] == "gateway" and not row["read_only"]:
            raise ValueError("the gateway key mount must be read-only")
        if row["component"] == "model" and not row["read_only"]:
            prepare_model_data_root(row["path"], args.plane)
        admit_mount(row["path"], row["component"], args.plane, mounts, uid)
    for row in admitted:
        if row["component"] == "model" and not row["read_only"]:
            prepare_private_data_mount(row["path"], uid)


def execute(args):
    if getattr(args, "prepare_model_state", False):
        if args.ensure or args.remove:
            raise ValueError("model state preparation cannot change a network")
        validate_model_arguments(args)
        prepare_model_state(args)
        return
    # For a removal the record is the proof, so a damaged one stops it.
    previous = (read_record if args.remove else read_record_or_none)(args.network)
    if args.remove:
        if args.ensure:
            raise ValueError("network removal cannot also create a network")
        if previous is None:
            # An absent network is an idempotent no-op. An existing one without
            # a record needs its exact guard as proof.
            existing = run(DOCKER + ["network", "ls", "--filter", "name=^" + args.network + "$",
                                     "--format", "{{.ID}}" ]).stdout.strip()
            if not existing:
                return
            previous = recover_record(existing, args)
        if previous["purpose"] != args.purpose or (args.network_id and args.network_id != previous["id"]):
            raise ValueError("runtime network admission changed")
        if network_exists(previous["id"]):
            network = inspect_network(previous["id"])
            if network["Name"] != args.network:
                raise ValueError("runtime network name changed")
            remove_network(network, args.purpose, previous["id"])
        else:
            # Recovery after a crash between successful Docker deletion and
            # nft cleanup. A recreated name has a different ID and table.
            remove_deleted_guard(previous["id"])
            forget_network(args.network)
        return
    if args.ensure:
        validate_model_arguments(args)
        parent = inspect_network("naim-" + args.plane + "-mesh")
        if parent.get("Driver") != "bridge" or not re.fullmatch("[a-f0-9]{64}", parent.get("Id", "")):
            raise ValueError("voice boundary needs its existing parent bridge")
        parent_bridge = parent.get("Options", {}).get("com.docker.network.bridge.name", "br-" + parent["Id"][:12])
        if not (Path("/sys/class/net") / parent_bridge / "bridge").is_dir():
            raise ValueError("voice bridge admission requires the host network namespace")
        if previous:
            if network_exists(previous["id"]):
                if inspect_network(previous["id"])["Name"] != args.network:
                    raise ValueError("previous admitted runtime network was renamed")
            else:
                remove_deleted_guard(previous["id"])
                forget_network(args.network)
                previous = None
        prepare_model_state(args)
        exists = run(DOCKER + ["network", "ls", "--filter", "name=^" + args.network + "$", "--format", "{{.ID}}" ]).stdout.strip()
        if not exists:
            run(DOCKER + ["network", "create", "--internal", "--ipv6=false",
                          "--label", PURPOSE_LABEL + "=" + args.purpose, args.network])
    network = inspect_network(args.network)
    table, rules = network_guard(network, args.controller_host, args.controller_port, args.purpose)
    if args.purpose in ("voice-model", "inference-model") and network.get("Labels", {}).get(PURPOSE_LABEL) != args.purpose:
        raise ValueError("voice model network lacks operator admission")
    if previous and previous["id"] != network["Id"]:
        remove_deleted_guard(previous["id"])
    store_record(network, args.purpose)
    bridge = network.get("Options", {}).get("com.docker.network.bridge.name", "br-" + network["Id"][:12])
    if not (Path("/sys/class/net") / bridge / "bridge").is_dir():
        raise ValueError("runtime bridge is absent from this host network namespace")
    guard_rules = rules
    if has_table(table):
        rules = f"delete table inet {table}\n" + rules
    run([NFT, "-f", "-"], input=rules)
    if not json.loads(run([NFT, "-j", "list", "table", "inet", table]).stdout).get("nftables"):
        raise ValueError("runtime network guard was not installed")
    store_rules(args.network, guard_rules)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("network", nargs="?")
    parser.add_argument("--restore-guards", action="store_true")
    # Docker must run: the boot phase before docker.service must not start it through its socket.
    parser.add_argument("--from-docker", action="store_true")
    parser.add_argument("--purpose", choices=("serving", "control", "voice-model", "inference-model"), default="serving")
    parser.add_argument("--controller-host")
    parser.add_argument("--controller-port", type=int)
    parser.add_argument("--plane")
    parser.add_argument("--mounts-json", default="[]")
    parser.add_argument("--control-seeds-json", default="[]")
    parser.add_argument("--ensure", action="store_true")
    parser.add_argument("--prepare-model-state", action="store_true")
    parser.add_argument("--remove", action="store_true")
    parser.add_argument("--network-id")
    args = parser.parse_args()
    if os.geteuid() != 0:
        raise SystemExit("runtime network guard requires root")
    if args.restore_guards:
        if args.network or args.ensure or args.remove or args.prepare_model_state:
            raise ValueError("guard restore takes no other operation")
        raise SystemExit(0 if restore_guards(args.from_docker) else 1)
    if not args.network or not re.fullmatch(r"naim-[a-zA-Z0-9_-]+-(?:private-mesh-v1|control-mesh-v1|voice-model-private-mesh-v1|inference-model-private-mesh-v1)", args.network):
        raise ValueError("unmanaged runtime network")
    with admission_lock(args.network):
        execute(args)


if __name__ == "__main__":
    main()
