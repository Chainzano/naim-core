#!/usr/bin/env python3
"""Check operator key installation on private temporary files only."""
import importlib.util
import os
from pathlib import Path
import stat
import tempfile
import unittest

SPEC = importlib.util.spec_from_file_location(
    "runtime_security_installer", Path(__file__).with_name("install-runtime-security.py"))
INSTALLER = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(INSTALLER)


class KnowledgeKeyTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name).resolve()
        self.path = self.root / "keys/active/token"

    def prepare(self):
        INSTALLER.prepare_knowledge_key(self.path, uid=os.geteuid(), anchor=self.root)

    def test_private_idempotent_key(self):
        self.prepare()
        first = self.path.read_bytes()
        self.prepare()
        self.assertEqual(first, self.path.read_bytes())
        self.assertEqual(stat.S_IMODE(self.path.stat().st_mode), 0o600)
        self.assertEqual(self.path.stat().st_nlink, 1)
        self.assertEqual(len(first.strip()), 64)

    def test_untrusted_existing_files(self):
        self.prepare()
        self.path.chmod(0o644)
        with self.assertRaises(ValueError):
            self.prepare()
        self.path.chmod(0o600)
        os.link(self.path, self.root / "alias")
        with self.assertRaises(ValueError):
            self.prepare()
        (self.root / "alias").unlink()
        self.path.write_bytes(b"invalid")
        with self.assertRaises(ValueError):
            self.prepare()
        self.assertEqual(self.path.read_bytes(), b"invalid")
        self.path.write_bytes(b"a" * 64 + b"\n\n")
        with self.assertRaises(ValueError):
            self.prepare()

    def test_symlink_and_untrusted_parent(self):
        self.prepare()
        self.path.rename(self.path.with_name("original"))
        self.path.symlink_to("original")
        with self.assertRaises(OSError):
            self.prepare()
        self.path.unlink()
        self.path.parent.chmod(0o777)
        with self.assertRaises(ValueError):
            self.prepare()
        self.assertFalse(self.path.exists())

    def test_parent_alias(self):
        (self.root / "target").mkdir()
        (self.root / "keys").symlink_to("target", target_is_directory=True)
        with self.assertRaises(OSError):
            self.prepare()
        self.assertEqual(list((self.root / "target").iterdir()), [])


if __name__ == "__main__":
    unittest.main()
