#!/usr/bin/env python3
"""Provision one trusted task-owner issuer, without printing a secret.

This pins a public key from an independently controlled client device. No
private key is created in, copied to, or printed by the serving system.
"""

import argparse
import json
import os
from pathlib import Path
import re
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import rsa


def write_exclusive(path, value, mode):
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, mode)
    with os.fdopen(fd, "w", encoding="utf-8") as handle:
        json.dump(value, handle, indent=2)
        handle.write("\n")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--plane", required=True)
    parser.add_argument("--principal", required=True)
    parser.add_argument("--issuer", required=True)
    parser.add_argument("--client-public-key", required=True)
    parser.add_argument("--target-head", required=True)
    parser.add_argument("--role", choices=("owner", "admin", "surface", "full-client"), required=True)
    parser.add_argument("--root", default="/var/lib/naim/egress")
    args = parser.parse_args()
    if os.geteuid() != 0:
        raise SystemExit("issuer provisioning requires root")
    if not all(re.fullmatch(r"[A-Za-z0-9_-]{1,128}", value) for value in (args.plane, args.principal, args.issuer, args.target_head)):
        raise SystemExit("invalid issuer identity")
    if args.issuer == args.target_head:
        raise SystemExit("Head cannot be its own data release issuer")
    root = Path(args.root)
    issuers = root / "issuers" / args.plane
    issuers.mkdir(parents=True, exist_ok=True, mode=0o750)
    os.chmod(issuers, 0o750)
    os.chown(issuers, 0, 18160)
    config_path = issuers / "issuers.json"
    if config_path.exists():
        raise SystemExit("issuer files already exist; use a reviewed key rotation procedure")
    public_pem = Path(args.client_public_key).read_bytes()
    key = serialization.load_pem_public_key(public_pem)
    if not isinstance(key, rsa.RSAPublicKey) or key.key_size < 2048:
        raise SystemExit("a client RSA public key of at least 2048 bits is required")
    row = {"publicKeyPem": public_pem.decode("ascii"), "principal": args.principal, "plane": args.plane,
           "operations": ["public.fetch", "public.search", "public.research"], "targetDeviceId": args.target_head,
           "role": args.role, "revoked": False}
    write_exclusive(config_path, {args.issuer: row}, 0o640)
    os.chown(config_path, 0, 18160)
    print("Client public key pinned. No task release was created.")


if __name__ == "__main__":
    main()
