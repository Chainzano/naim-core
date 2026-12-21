import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import Mock, patch

from speech_audit import run_job


class SpeechAuditTests(unittest.TestCase):
    def test_audit_uses_each_recordings_language(self):
        rows = [
            {"dataset_source_name": "mixed", "source_id": language, "audio_path": language,
             "language": language, "text": text, "duration_seconds": seconds}
            for language, text, seconds in [("en", "one", 4), ("ru", "dva", 10)]
        ]
        for unsupported in (False, True):
            with self.subTest(unsupported=unsupported), tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                progress = Mock()
                progress.should_stop.return_value = False
                job = {"dataset_source": str(root / "train.jsonl"), "base_model_path": str(root / "whisper"),
                       "output_root": str(root),
                       "training_config": {"split": "train", "audit_sources": ["mixed"], "audit_per_length": 1}}
                second = ValueError("unsupported language") if unsupported else {"text": "dva"}
                transcribe = Mock(side_effect=[{"text": "one"}, second])
                with (
                    patch("torch.cuda.is_available", return_value=True),
                    patch("audio_ctc.load_manifest", return_value=rows),
                    patch("audio_ctc.read_audio", side_effect=lambda path: path),
                    patch("speech_teacher.transcriber", return_value=transcribe),
                ):
                    if unsupported:
                        with self.assertRaisesRegex(ValueError, "unsupported language"):
                            run_job(job, progress)
                        self.assertFalse((root / "audit.json").exists())
                    else:
                        run_job(job, progress)
                        audit = json.loads((root / "audit.json").read_text())
                        self.assertFalse(audit["labels_changed"])
                        self.assertEqual([row["language"] for row in audit["records"]], ["en", "ru"])
                        self.assertEqual([row["disagreement_wer"] for row in audit["records"]], [0.0, 0.0])
                self.assertEqual([call.args for call in transcribe.call_args_list], [("en", "en"), ("ru", "ru")])


if __name__ == "__main__":
    unittest.main()
