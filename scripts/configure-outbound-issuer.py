#!/usr/bin/env python3
"""Pin a trusted client device as a data release issuer of a plane.

This pins the public key of an independently controlled client device. No
private key is created in, copied to, or printed by the serving system. The
key comes from a PEM file or from the enrolled devices of a Maglev mesh
registry. An issuer that is already pinned is never replaced: key rotation
and revocation need a reviewed procedure.

The script also makes the state folder of the plane broker. The outbound
broker service mounts both folders (see OutboundBrokerComposeService).
"""

import argparse
import json
import os
from pathlib import Path
import re
import tempfile

from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import rsa

BROKER_ID = 18160
ROLES = ("owner", "admin", "surface", "full-client")
OPERATIONS = ["public.fetch", "public.search", "public.research"]
IDENTITY = re.compile(r"[A-Za-z0-9_-]{1,128}")


class IssuerProvisioner:
    """Writes the issuer registry and the state folder of one plane broker."""

    def __init__(self, root, owner_uid=0, broker_uid=BROKER_ID, broker_gid=BROKER_ID):
        self.root = Path(root)
        self.owner_uid = owner_uid
        self.broker_uid = broker_uid
        self.broker_gid = broker_gid

    def pin(self, plane, issuer, row):
        issuers = self.root / "issuers" / plane
        self.folder(issuers, 0o750, self.owner_uid, self.broker_gid)
        self.folder(self.root / "state" / plane, 0o700, self.broker_uid, self.broker_gid)
        path = issuers / "issuers.json"
        registry = {}
        if path.exists():
            registry = json.loads(path.read_text(encoding="utf-8"))
            if not isinstance(registry, dict):
                raise SystemExit("the issuer registry must be an object")
        if issuer in registry:
            raise SystemExit("the issuer is already pinned; use a reviewed key rotation procedure")
        registry[issuer] = row
        fd, name = tempfile.mkstemp(dir=issuers, prefix=".issuers.", suffix=".new")
        temporary = Path(name)
        try:
            with os.fdopen(fd, "w", encoding="utf-8") as handle:
                json.dump(registry, handle, indent=2)
                handle.write("\n")
                handle.flush()
                os.fsync(handle.fileno())
            os.chmod(temporary, 0o640)
            os.chown(temporary, self.owner_uid, self.broker_gid)
            os.replace(temporary, path)
        except BaseException:
            temporary.unlink(missing_ok=True)
            raise
        directory = os.open(issuers, os.O_RDONLY)
        try:
            os.fsync(directory)
        finally:
            os.close(directory)

    @staticmethod
    def folder(path, mode, uid, gid):
        path.mkdir(parents=True, exist_ok=True, mode=mode)
        os.chown(path, uid, gid)
        os.chmod(path, mode)


class ClientKeySource:
    """Reads the public key and role of one client device."""

    @staticmethod
    def from_pem(path, role):
        if role is None:
            raise SystemExit("--role is required with --client-public-key")
        return Path(path).read_bytes(), role

    @staticmethod
    def from_mesh_registry(path, device_id, principal):
        registry = json.loads(Path(path).read_text(encoding="utf-8"))
        if not isinstance(registry, dict) or not isinstance(registry.get("devices"), list):
            raise SystemExit("the mesh registry has no device list")
        devices = [row for row in registry["devices"]
                   if isinstance(row, dict) and row.get("deviceId") == device_id]
        if len(devices) != 1:
            raise SystemExit("the device is not enrolled in the mesh registry")
        device = devices[0]
        if device.get("revokedAt"):
            raise SystemExit("the device is revoked")
        if device.get("principalId") != principal:
            raise SystemExit("the device belongs to another principal")
        pem = device.get("publicKeyPem")
        if not isinstance(pem, str) or not pem or not pem.isascii():
            raise SystemExit("the device has no public key")
        return pem.encode("ascii"), device.get("role")


def issuer_row(public_pem, role, principal, plane, target_head):
    if role not in ROLES:
        raise SystemExit("the device role cannot release data")
    try:
        key = serialization.load_pem_public_key(public_pem)
        public_pem.decode("ascii")
    except (ValueError, UnicodeError) as failure:
        raise SystemExit("invalid client public key") from failure
    if not isinstance(key, rsa.RSAPublicKey) or key.key_size < 2048:
        raise SystemExit("a client RSA public key of at least 2048 bits is required")
    return {"publicKeyPem": public_pem.decode("ascii"), "principal": principal, "plane": plane,
            "operations": list(OPERATIONS), "targetDeviceId": target_head, "role": role,
            "revoked": False}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--plane", required=True)
    parser.add_argument("--principal", required=True)
    parser.add_argument("--issuer", required=True, help="device ID of the client device")
    parser.add_argument("--target-head", required=True, help="device ID of the Head that receives the approvals")
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--client-public-key", help="PEM file with the client public key")
    source.add_argument("--mesh-registry", help="Maglev mesh registry with the enrolled device")
    parser.add_argument("--role", choices=ROLES, help="device role; only with --client-public-key")
    parser.add_argument("--root", default="/var/lib/naim/egress")
    args = parser.parse_args()
    if os.geteuid() != 0:
        raise SystemExit("issuer provisioning requires root")
    if not all(IDENTITY.fullmatch(value) for value in (args.plane, args.principal, args.issuer, args.target_head)):
        raise SystemExit("invalid issuer identity")
    if args.issuer == args.target_head:
        raise SystemExit("Head cannot be its own data release issuer")
    if args.mesh_registry:
        if args.role is not None:
            raise SystemExit("--role comes from the mesh registry")
        public_pem, role = ClientKeySource.from_mesh_registry(args.mesh_registry, args.issuer, args.principal)
    else:
        public_pem, role = ClientKeySource.from_pem(args.client_public_key, args.role)
    row = issuer_row(public_pem, role, args.principal, args.plane, args.target_head)
    IssuerProvisioner(args.root).pin(args.plane, args.issuer, row)
    print("Client public key pinned. No task release was created.")


if __name__ == "__main__":
    main()
