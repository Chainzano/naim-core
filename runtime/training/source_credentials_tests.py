"""Check private source mounts and enforce the node-sealed profile scope."""
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from source_credentials import load


class SourceCredentialTests(unittest.TestCase):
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
