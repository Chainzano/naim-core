"""Actual Linux UID/key admission controls. No model code or service is started."""
import importlib.util
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest import mock

if os.name != "posix" or not hasattr(os, "geteuid") or os.geteuid() != 0:
    print("The voice key identity fixture requires the Linux operator runtime")
    raise SystemExit(77)

SOURCE = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("service_key", SOURCE / "runtime/voice-maker/service_key.py")
key_store = importlib.util.module_from_spec(spec)
spec.loader.exec_module(key_store)


def as_identity(uid, operation):
    reader, writer = os.pipe()
    child = os.fork()
    if child == 0:
        os.close(reader)
        try:
            os.setgroups([])
            os.setgid(uid)
            os.setuid(uid)
            result = {"uid": os.getuid(), "groups": os.getgroups(), "passed": bool(operation())}
        except OSError as error:
            result = {"uid": os.getuid(), "groups": os.getgroups(), "errno": error.errno, "passed": False}
        except Exception:
            result = {"uid": os.getuid(), "groups": os.getgroups(), "passed": False}
        with os.fdopen(writer, "w") as output:
            json.dump(result, output)
        os._exit(0)
    os.close(writer)
    with os.fdopen(reader) as stream:
        result = json.load(stream)
    _, status = os.waitpid(child, 0)
    if status != 0:
        raise AssertionError("The synthetic identity probe failed")
    return result


class VoiceKeyIdentities(unittest.TestCase):
    def test_fresh_key_rotation_and_restart_keep_model_identities_out(self):
        with tempfile.TemporaryDirectory(prefix="naim-voice-identities-", dir="/run") as directory:
            root = Path(directory)
            root.chmod(0o755)
            with mock.patch.object(key_store, "KEY_ROOT", root):
                key = key_store.prepare_service_token("synthetic")
                old = key_store.read_service_token("synthetic", str(key))
                first = key.stat()
                self.assertEqual((first.st_uid, first.st_gid, first.st_mode & 0o777), (0, 10002, 0o640))
                self.assertEqual(key_store.prepare_service_token("synthetic"), key)
                self.assertEqual(key.stat().st_ino, first.st_ino)
                for uid in (10002, 10003, 10004):
                    result = as_identity(uid, lambda: key_store.read_service_token("synthetic", str(key)) == old)
                    self.assertEqual(result["groups"], [])
                    self.assertEqual(result["passed"], uid == 10002, result)
                    # Check OS access independently of the token admission code.
                    raw = as_identity(uid, lambda: key.read_bytes().strip() == old)
                    self.assertEqual(raw["passed"], uid == 10002, raw)
                key_store.prepare_service_token("synthetic", rotate=True)
                current = key_store.read_service_token("synthetic", str(key))
                self.assertNotEqual(current, old)
                self.assertEqual(key_store.prepare_service_token("synthetic"), key)
                self.assertEqual(key_store.read_service_token("synthetic", str(key)), current)
                for uid in (10002, 10003, 10004):
                    self.assertEqual(as_identity(uid, lambda: key.read_bytes().strip() == current)["passed"],
                                     uid == 10002)

    def test_existing_private_key_is_admitted_without_changing_its_bytes(self):
        with tempfile.TemporaryDirectory(prefix="naim-voice-existing-", dir="/run") as directory:
            root = Path(directory)
            root.chmod(0o755)
            key = root / "synthetic/active/token"
            key.parent.mkdir(parents=True)
            key.write_bytes(b"synthetic-existing-key-" + b"8" * 40)
            key.chmod(0o600)
            original = key.read_bytes()
            inode = key.stat().st_ino
            with mock.patch.object(key_store, "KEY_ROOT", root):
                key_store.prepare_service_token("synthetic")
                self.assertEqual(key.read_bytes(), original)
                self.assertEqual(key.stat().st_ino, inode)
                self.assertEqual((key.stat().st_uid, key.stat().st_gid, key.stat().st_mode & 0o777),
                                 (0, 10002, 0o640))
                for uid in (10002, 10003, 10004):
                    self.assertEqual(as_identity(uid, lambda: key.read_bytes() == original)["passed"], uid == 10002)


if __name__ == "__main__":
    unittest.main()
