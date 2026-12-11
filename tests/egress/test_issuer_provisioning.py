"""Issuer provisioning tests for the outbound broker (synthetic keys and devices)."""

import importlib.util
import json
import os
from pathlib import Path
import stat
import sys
import tempfile
import unittest

from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import ec, rsa

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "runtime/egress"))
from policy import load_issuers

SPEC = importlib.util.spec_from_file_location("configure_outbound_issuer", ROOT / "scripts/configure-outbound-issuer.py")
PROVISIONING = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(PROVISIONING)


def public_pem(key):
    return key.public_key().public_bytes(serialization.Encoding.PEM,
                                          serialization.PublicFormat.SubjectPublicKeyInfo)


KEY = rsa.generate_private_key(public_exponent=65537, key_size=2048)
SECOND = rsa.generate_private_key(public_exponent=65537, key_size=2048)


class IssuerProvisioningTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.root = Path(self.temporary.name)
        self.provisioner = PROVISIONING.IssuerProvisioner(
            self.root, owner_uid=os.getuid(), broker_uid=os.getuid(), broker_gid=os.getgid())

    def tearDown(self):
        self.temporary.cleanup()

    def registry(self, devices):
        path = self.root / "mesh-registry.json"
        path.write_text(json.dumps({"schema": "maglev.mesh.registry.v1", "devices": devices}), encoding="utf-8")
        return path

    def device(self, device_id, key=KEY, **changes):
        row = {"deviceId": device_id, "role": "surface", "revokedAt": "", "principalId": "principal-test",
               "publicKeyPem": public_pem(key).decode("ascii")}
        row.update(changes)
        return row

    def pin(self, device_id, registry, target="head-device"):
        pem, role = PROVISIONING.ClientKeySource.from_mesh_registry(registry, device_id, "principal-test")
        row = PROVISIONING.issuer_row(pem, role, "principal-test", "plane-test", target)
        self.provisioner.pin("plane-test", device_id, row)

    def test_registry_device_is_pinned_and_broker_loads_it(self):
        registry = self.registry([self.device("desktop-device"), self.device("phone-device", SECOND)])
        self.pin("desktop-device", registry)
        self.pin("phone-device", registry)
        path = self.root / "issuers/plane-test/issuers.json"
        issuers = load_issuers(str(path))
        self.assertEqual(set(issuers), {"desktop-device", "phone-device"})
        desktop = issuers["desktop-device"]
        self.assertEqual((desktop.principal, desktop.plane, desktop.target, desktop.role),
                         ("principal-test", "plane-test", "head-device", "surface"))
        self.assertEqual(desktop.public_key, public_pem(KEY))
        self.assertEqual(desktop.operations, frozenset(PROVISIONING.OPERATIONS))
        self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o640)
        self.assertEqual(stat.S_IMODE((self.root / "issuers/plane-test").stat().st_mode), 0o750)
        self.assertEqual(stat.S_IMODE((self.root / "state/plane-test").stat().st_mode), 0o700)
        self.assertNotIn("PRIVATE", path.read_text(encoding="utf-8"))
        self.assertEqual(sorted(item.name for item in (self.root / "issuers/plane-test").iterdir()),
                         ["issuers.json"])

    def test_pinned_issuer_is_never_replaced(self):
        registry = self.registry([self.device("desktop-device")])
        self.pin("desktop-device", registry)
        before = (self.root / "issuers/plane-test/issuers.json").read_bytes()
        replaced = self.registry([self.device("desktop-device", SECOND)])
        with self.assertRaisesRegex(SystemExit, "already pinned"):
            self.pin("desktop-device", replaced)
        self.assertEqual((self.root / "issuers/plane-test/issuers.json").read_bytes(), before)

    def test_registry_rejects_devices_without_release_permission(self):
        cases = {
            "not enrolled": [self.device("other-device")],
            "revoked": [self.device("desktop-device", revokedAt="1791629410035")],
            "another principal": [self.device("desktop-device", principalId="principal-other")],
            "no public key": [self.device("desktop-device", publicKeyPem="")],
            "cannot release": [self.device("desktop-device", role="guest")],
            "two entries": [self.device("desktop-device"), self.device("desktop-device", SECOND)],
        }
        for name, devices in cases.items():
            with self.subTest(name), self.assertRaises(SystemExit):
                self.pin("desktop-device", self.registry(devices))
        self.assertFalse((self.root / "issuers/plane-test/issuers.json").exists())

    def test_small_or_non_rsa_keys_are_rejected(self):
        weak = rsa.generate_private_key(public_exponent=65537, key_size=1024)
        curve = ec.generate_private_key(ec.SECP256R1())
        for key in (weak, curve):
            with self.subTest(type(key).__name__), self.assertRaisesRegex(SystemExit, "2048"):
                PROVISIONING.issuer_row(public_pem(key), "surface", "principal-test", "plane-test", "head-device")

    def test_malformed_key_is_a_clean_error(self):
        with self.assertRaisesRegex(SystemExit, "invalid client public key"):
            PROVISIONING.issuer_row(b"-----BEGIN PUBLIC KEY-----\nnot a key\n-----END PUBLIC KEY-----\n",
                                    "surface", "principal-test", "plane-test", "head-device")

    def test_pem_source_needs_an_explicit_role(self):
        path = self.root / "client.pem"
        path.write_bytes(public_pem(KEY))
        with self.assertRaisesRegex(SystemExit, "--role"):
            PROVISIONING.ClientKeySource.from_pem(path, None)
        self.assertEqual(PROVISIONING.ClientKeySource.from_pem(path, "owner"), (public_pem(KEY), "owner"))


if __name__ == "__main__":
    unittest.main()
