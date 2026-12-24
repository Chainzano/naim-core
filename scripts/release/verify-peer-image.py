#!/usr/bin/env python3
"""Check one platform in a local OCI blob store against a trusted release."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import sys


INDEX = {"application/vnd.oci.image.index.v1+json",
         "application/vnd.docker.distribution.manifest.list.v2+json"}
MANIFEST = {"application/vnd.oci.image.manifest.v1+json",
            "application/vnd.docker.distribution.manifest.v2+json"}
CONFIG = {"application/vnd.oci.image.config.v1+json",
          "application/vnd.docker.container.image.v1+json"}
LAYER = {"application/vnd.oci.image.layer.v1.tar" + suffix
         for suffix in ("", "+gzip", "+zstd")}
LAYER.add("application/vnd.docker.image.rootfs.diff.tar.gzip")
MAX_METADATA = 16 * 1024 * 1024


def require(condition, message):
    if not condition:
        raise ValueError(message)


def unique_object(pairs):
    result = {}
    for key, value in pairs:
        require(key not in result, "duplicate JSON field")
        result[key] = value
    return result


def metadata(raw):
    obj = json.loads(raw, object_pairs_hook=unique_object)
    require(isinstance(obj, dict), "expected a JSON object")
    return obj


def check_digest(value):
    require(isinstance(value, str) and re.fullmatch(r"sha256:[0-9a-f]{64}", value),
            "expected a SHA-256 digest")
    return value


def checked_blob(folder, descriptor, allowed, *, layer=False):
    require(isinstance(descriptor, dict) and descriptor.get("mediaType") in allowed,
            "unexpected blob type")
    size = descriptor.get("size")
    require(type(size) is int and size >= 0, "invalid blob size")
    digest = check_digest(descriptor.get("digest"))
    return read_blob(folder, digest, size, layer=layer)


def read_blob(folder, digest, size=None, *, layer=False):
    # Only a validated digest supplies a file name. Never follow descriptor URLs.
    path = folder / digest.removeprefix("sha256:")
    require(not path.is_symlink() and path.is_file(), f"missing regular blob {digest}")
    actual = path.stat().st_size
    require(size is None or actual == size, f"wrong size for {digest}")
    hasher = hashlib.sha256()
    with path.open("rb") as stream:
        if layer:
            total = 0
            while block := stream.read(1024 * 1024):
                total += len(block)
                require(total <= size, f"layer grew while reading {digest}")
                hasher.update(block)
            require(total == size, f"layer size changed for {digest}")
        else:
            raw = stream.read(MAX_METADATA + 1)
            require(len(raw) == actual <= MAX_METADATA, "invalid metadata size")
            hasher.update(raw)
    require("sha256:" + hasher.hexdigest() == digest, f"wrong checksum for {digest}")
    return digest if layer else metadata(raw)


def platform_matches(info, arch):
    return (isinstance(info, dict) and info.get("os") == "linux"
            and info.get("architecture") == arch
            and info.get("variant", "") in (("", "v8") if arch == "arm64" else ("",)))


def config_string_array(value, field):
    if value is None:
        return []
    require(isinstance(value, list) and all(isinstance(item, str) for item in value),
            f"invalid runtime configuration field {field}")
    return value


def normalize_runtime_config(config):
    if config is None:
        return {}
    require(isinstance(config, dict), "invalid image runtime configuration")
    normalized = {}
    for field in ("Cmd", "Env", "Entrypoint", "Shell"):
        value = config_string_array(config.get(field), field)
        if value:
            normalized[field] = value
    for field in ("User", "WorkingDir", "StopSignal"):
        value = config.get(field)
        if value is None:
            continue
        require(isinstance(value, str), f"invalid runtime configuration field {field}")
        if value:
            normalized[field] = value

    health = config.get("Healthcheck")
    if health is not None:
        timings = {"Timeout", "Interval", "Retries", "StartPeriod", "StartInterval"}
        require(isinstance(health, dict) and health.keys() <= timings | {"Test"},
                "invalid runtime configuration field Healthcheck")
        checked = {}
        test = config_string_array(health.get("Test"), "Healthcheck.Test")
        if test:
            checked["Test"] = test
        for field in timings:
            value = health.get(field)
            if value is None:
                continue
            require(type(value) is int and 0 <= value <= (1 << 63) - 1,
                    f"invalid runtime configuration field Healthcheck.{field}")
            if value:
                checked[field] = value
        if checked:
            normalized["Healthcheck"] = checked
    return normalized


def runtime_pin(layer_pin, config):
    if layer_pin is None:
        return None
    payload = {"config": config, "layer_pin": layer_pin, "version": 1}
    encoded = json.dumps(payload, ensure_ascii=False, separators=(",", ":"), sort_keys=True)
    return "sha256:" + hashlib.sha256(encoded.encode("utf-8")).hexdigest()


def verify(args):
    with args.release.open("rb") as stream:
        raw = stream.read(MAX_METADATA + 1)
    require(len(raw) <= MAX_METADATA, "release metadata too large")
    release = metadata(raw)
    for field in ("registry", "project", "tag"):
        require(isinstance(release.get(field), str) and release[field], f"missing release {field}")
    require(isinstance(release.get("images"), dict), "missing release images")
    reference = release["images"].get(args.image)
    require(isinstance(reference, str), "image missing from release")
    repo, _, digest = reference.partition("@")
    require(repo == f"{release['registry']}/{release['project']}/{args.image}",
            "release repository does not match the selected image")
    check_digest(digest)
    if "platforms" in release:
        require(isinstance(release["platforms"], dict), "invalid platform map")
        platforms = release["platforms"][args.image]
        require(isinstance(platforms, list) and args.platform in platforms,
                "platform missing from release")

    folder = args.layout / "blobs" / "sha256"
    require(not folder.is_symlink() and not folder.parent.is_symlink(),
            "expected local blob directories")
    arch = args.platform.split("/")[1]
    manifest = read_blob(folder, digest)
    if manifest.get("mediaType") in INDEX:
        require(manifest.get("schemaVersion") == 2 and isinstance(manifest.get("manifests"), list),
                "invalid image index")
        for entry in manifest["manifests"]:
            require(isinstance(entry, dict) and isinstance(entry.get("annotations", {}), dict),
                    "invalid index entry")
        matches = [item for item in manifest["manifests"]
                   if platform_matches(item.get("platform"), arch)
                   and item.get("annotations", {}).get("vnd.docker.reference.type")
                   != "attestation-manifest"]
        require(len(matches) == 1, "expected exactly one matching platform manifest")
        descriptor = matches[0]
        manifest = checked_blob(folder, descriptor, MANIFEST)
        require(manifest.get("mediaType") == descriptor["mediaType"], "manifest type mismatch")
        digest = descriptor["digest"]

    require(manifest.get("schemaVersion") == 2 and manifest.get("mediaType") in MANIFEST
            and isinstance(manifest.get("layers"), list), "invalid image manifest")
    config = checked_blob(folder, manifest["config"], CONFIG)
    require(platform_matches(config, arch), "image configuration platform mismatch")
    runtime_config = normalize_runtime_config(config.get("config"))
    rootfs = config.get("rootfs")
    require(isinstance(rootfs, dict) and rootfs.get("type") == "layers"
            and isinstance(rootfs.get("diff_ids"), list)
            and len(rootfs["diff_ids"]) == len(manifest["layers"]), "invalid image layer list")
    for value in rootfs["diff_ids"]:
        check_digest(value)
    # Verify the stored bytes. Compressed layer digests differ from diff_ids.
    layers = [checked_blob(folder, item, LAYER, layer=True) for item in manifest["layers"]]
    # Match PeerImagePolicy::kContentInspectFormat. Docker reports uncompressed
    # diff IDs here, not the digests of the stored registry layers.
    ordered = json.dumps(rootfs["diff_ids"], separators=(",", ":"))
    inspect_text = f"{args.platform} {ordered}".encode("ascii")
    pin = "sha256:" + hashlib.sha256(inspect_text).hexdigest() if layers else None
    return {"image": reference, "platform": args.platform, "manifest_digest": digest,
            "layer_pin": pin, "runtime_pin": runtime_pin(pin, runtime_config),
            "config_digest": manifest["config"]["digest"], "layers": layers}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--release", required=True, type=Path, help="trusted release manifest")
    parser.add_argument("--layout", required=True, type=Path, help="directory with blobs/sha256")
    parser.add_argument("--image", required=True, help="image key in the release manifest")
    parser.add_argument("--platform", required=True, choices=["linux/amd64", "linux/arm64"])
    try:
        result = verify(parser.parse_args())
    except (OSError, ValueError, TypeError, KeyError, RecursionError) as error:
        print(f"Image verification failed. {error}", file=sys.stderr)
        return 1
    print(json.dumps(result, sort_keys=True))
    return 0


if __name__ == "__main__":
    sys.exit(main())
