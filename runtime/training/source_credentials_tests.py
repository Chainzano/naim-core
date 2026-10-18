"""Check scoped source access and stable acquisition identities."""
import json
import os
from pathlib import Path
import tempfile
from types import ModuleType, SimpleNamespace
import unittest
from unittest.mock import Mock, patch

from source_credentials import load
from executors.core import fetch


class SourceCredentialTests(unittest.TestCase):
    def test_public_s3_source_does_not_use_ambient_credentials(self):
        from fsspec.implementations.memory import MemoryFileSystem
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            fs = MemoryFileSystem(); fs.pipe('/bucket/data.jsonl', b'{"text":"public data"}\n')
            resolver = Mock(return_value=(fs, '/bucket/data.jsonl'))
            environment = {"NAIM_EXECUTOR_OUTPUT": str(root), "NAIM_TRAINING_JOB_ID": "public-source", "NAIM_EXECUTOR_ASSIGNMENT": "1",
                           "AWS_ACCESS_KEY_ID": "ambient-key-must-not-be-used", "AWS_SECRET_ACCESS_KEY": "ambient-secret-must-not-be-used"}
            with patch.dict(os.environ, environment), patch('fsspec.core.url_to_fs', resolver), patch('executors.core.result') as saved:
                fetch({"parameters": {"source_type": "s3", "source": "s3://bucket/data.jsonl", "credential_profile": ""}}, root, 'dataset')
            self.assertEqual(resolver.call_args.kwargs, {"anon": True})
            self.assertEqual((root / 'source/data.jsonl').read_text(), '{"text":"public data"}\n')
            self.assertNotIn('ambient-', json.dumps(saved.call_args.args))
            fs.rm('/bucket/data.jsonl')

    def test_hub_receipt_timestamps_do_not_change_artifact_identity(self):
        hub = ModuleType('huggingface_hub')
        api = Mock(); api.repo_info.return_value = SimpleNamespace(sha='c' * 40)
        hub.HfApi = Mock(return_value=api)
        calls = []
        def snapshot(source, *, local_dir, **options):
            folder = Path(local_dir); folder.mkdir()
            (folder / 'weights.bin').write_bytes(b'unchanged source bytes')
            receipts = folder / '.cache/huggingface'; receipts.mkdir(parents=True)
            (receipts / 'download.metadata').write_text(str(len(calls)))
            calls.append(options)
        hub.snapshot_download = snapshot
        with tempfile.TemporaryDirectory() as temp, patch.dict('sys.modules', {'huggingface_hub': hub}), patch('executors.core.result') as saved:
            identities = []
            for index in range(2):
                root = Path(temp) / str(index); root.mkdir()
                fetch({"parameters": {"source_type": "huggingface", "source": "fixture/model", "include_patterns": ['*.bin']}}, root, 'model')
                identities.append(saved.call_args.args[0]['output']['sha256'])
            self.assertEqual(identities[0], identities[1])
            self.assertTrue(all(call['revision'] == 'c' * 40 and call['allow_patterns'] == ['*.bin'] for call in calls))

    def test_source_scope_profile_and_private_file_are_required(self):
        with tempfile.TemporaryDirectory() as temp:
            file = Path(temp) / "credential.json"
            profile = {"id": "private-data", "kind": "huggingface", "source_scope": "fixture/", "endpoint_url": "", "credentials": {"token": "fixture-secret"}}
            file.write_text(json.dumps(profile)); file.chmod(0o600)
            params = {"credential_profile": "private-data", "source_type": "huggingface", "source": "fixture/data"}
            with patch.dict(os.environ, {"NAIM_TRAINING_CREDENTIALS_FILE": str(file)}):
                self.assertEqual(load(params)["credentials"]["token"], "fixture-secret")
                for changed in [{"source": "other/data"}, {"credential_profile": "other"}, {"source_type": "s3"}, {"source": "fixture/../other"}]:
                    with self.assertRaises(ValueError): load({**params, **changed})
                file.chmod(0o644)
                with self.assertRaisesRegex(ValueError, "private"): load(params)
            with patch.dict(os.environ, {}, clear=True):
                with self.assertRaisesRegex(ValueError, "worker"): load(params)
            self.assertIsNone(load({"credential_profile": ""}))


if __name__ == "__main__":
    unittest.main()
