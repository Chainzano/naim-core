#!/usr/bin/env python3
"""Use real private directories; no mounts, services, or production paths."""
import importlib.util
import os
from pathlib import Path
import stat
import tempfile
import unittest
from unittest.mock import patch


spec = importlib.util.spec_from_file_location(
    "runtime_parents", Path(__file__).with_name("migrate-runtime-parents.py"))
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)


class MigrationTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.root = Path(self.temporary.name).resolve()
        self.storage = self.root / "storage"
        self.node = self.root / "node"
        self.runtime = self.storage / "runtime"
        self.weights = self.storage / "models" / "selected"
        self.receipts = self.root / "receipts"
        for path in (self.storage, self.node, self.runtime, self.weights, self.receipts):
            path.mkdir(parents=True, exist_ok=True)
        for path in (self.storage, self.node, self.runtime, self.weights.parent):
            path.chmod(0o775)
        self.receipts.chmod(0o700)
        self.alias = self.node / "runtime"
        self.alias.symlink_to(self.runtime, target_is_directory=True)
        self.model = self.weights / "model.gguf"
        self.model.write_bytes(b"Unchanged model bytes\x00\xff")
        self.receipt = self.receipts / "migration.json"
        self.options = {"uid": os.geteuid(), "anchor": self.root,
                        "managed": (self.storage, self.node)}

    def tearDown(self):
        self.temporary.cleanup()

    def plan(self):
        return m.plan(self.alias, [self.weights], control_root=self.node,
                      gid=os.getegid(), **self.options)

    def mode(self, path):
        return stat.S_IMODE(path.stat().st_mode)

    def test_review_apply_and_exact_rollback(self):
        unrelated = self.storage / "unrelated"
        unrelated.mkdir(mode=0o777)
        unrelated.chmod(0o777)
        before = self.model.read_bytes(), self.weights.stat(), self.model.stat()
        proposal = self.plan()
        self.assertEqual(proposal["mappings"][0]["canonical"], str(self.runtime))
        self.assertEqual(self.mode(self.runtime), 0o775)
        m.apply(proposal, self.receipt, **self.options)
        self.assertEqual(self.mode(self.storage), 0o755)
        self.assertEqual(self.mode(self.runtime), 0o755)
        self.assertEqual(self.mode(unrelated), 0o777)
        self.assertEqual(self.mode(self.receipt), 0o600)
        self.assertEqual(before, (self.model.read_bytes(), self.weights.stat(), self.model.stat()))
        m.rollback(self.receipt, **self.options)
        m.rollback(self.receipt, **self.options)
        self.assertEqual(self.mode(self.runtime), 0o775)
        self.assertEqual(self.mode(self.storage), 0o775)
        self.assertEqual(self.mode(self.node), 0o775)
        self.assertEqual(self.mode(unrelated), 0o777)

    def test_external_alias_and_parent_traversal_are_refused(self):
        self.alias.unlink()
        self.alias.symlink_to(self.receipts, target_is_directory=True)
        with self.assertRaises(ValueError):
            self.plan()
        with self.assertRaises(ValueError):
            m.plan(self.storage / ".." / "storage", [], control_root=self.node,
                   gid=os.getegid(), **self.options)

    def test_replaced_directory_is_not_modified(self):
        proposal = self.plan()
        saved = self.storage / "old-runtime"
        self.runtime.rename(saved)
        self.runtime.mkdir(mode=0o700)
        with self.assertRaises(ValueError):
            m.apply(proposal, self.receipt, **self.options)
        self.assertEqual(self.mode(self.runtime), 0o700)
        with self.assertRaises(ValueError):
            m.rollback(self.receipt, **self.options)
        self.runtime.rmdir()
        saved.rename(self.runtime)
        m.rollback(self.receipt, **self.options)
        self.assertEqual(self.mode(self.storage), 0o775)

    def test_symlink_replacement_is_not_followed(self):
        proposal = self.plan()
        saved = self.storage / "old-runtime"
        self.runtime.rename(saved)
        self.runtime.symlink_to(self.receipts, target_is_directory=True)
        with self.assertRaises(OSError):
            m.apply(proposal, self.receipt, **self.options)
        self.assertEqual(self.mode(self.receipts), 0o700)
        self.runtime.unlink()
        saved.rename(self.runtime)
        m.rollback(self.receipt, **self.options)

    def test_failed_final_receipt_recovers_from_prepared_journal(self):
        persist = m.persist

        def fail_final(path, record, **options):
            if record["status"] == "applied":
                raise OSError("Fixture storage failure after directory changes")
            return persist(path, record, **options)

        with patch.object(m, "persist", side_effect=fail_final):
            with self.assertRaises(OSError):
                m.apply(self.plan(), self.receipt, **self.options)
        retained = m.load_receipt(self.receipt, uid=os.geteuid(), anchor=self.root)
        self.assertEqual(retained["status"], "prepared")
        self.assertEqual(self.mode(self.runtime), 0o755)
        m.rollback(self.receipt, **self.options)
        self.assertEqual(self.mode(self.runtime), 0o775)

    def test_uncontrolled_receipt_and_link_are_refused_before_changes(self):
        proposal = self.plan()
        self.receipts.chmod(0o777)
        with self.assertRaises(ValueError):
            m.apply(proposal, self.receipt, **self.options)
        self.assertEqual(self.mode(self.runtime), 0o775)
        self.receipts.chmod(0o700)
        m.apply(proposal, self.receipt, **self.options)
        linked = self.receipts / "linked.json"
        os.link(self.receipt, linked)
        with self.assertRaises(ValueError):
            m.rollback(self.receipt, **self.options)

    def test_existing_receipt_and_changed_metadata_are_preserved(self):
        proposal = self.plan()
        m.apply(proposal, self.receipt, **self.options)
        with self.assertRaises(FileExistsError):
            m.apply(proposal, self.receipt, **self.options)
        self.runtime.chmod(0o750)
        with self.assertRaises(ValueError):
            m.rollback(self.receipt, **self.options)
        self.assertEqual(self.mode(self.runtime), 0o750)

    @unittest.skipUnless(os.geteuid() == 0, "Actual owner changes require root")
    def test_real_owner_change_and_restore(self):
        os.chown(self.node, 12345, 12345)
        m.apply(self.plan(), self.receipt, **self.options)
        self.assertEqual(self.node.stat().st_uid, 0)
        m.rollback(self.receipt, **self.options)
        self.assertEqual(self.node.stat().st_uid, 12345)
        self.assertEqual(self.node.stat().st_gid, 12345)


if __name__ == "__main__":
    unittest.main()
