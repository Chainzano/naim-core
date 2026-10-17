"""Keep cache dictionaries portable without duplicating frozen model weights."""
from pathlib import Path
import tempfile
import unittest

from speech_cache import copy_vocabulary


class CacheVocabularyTests(unittest.TestCase):
    def test_only_decoder_files_are_copied_from_a_saved_reader(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); source = root / "reader"; source.mkdir()
            (source / "words.json").write_text('["<unk>","word"]')
            (source / "prototypes.safetensors").write_bytes(b"word-vectors")
            (source / "reader.safetensors").write_bytes(b"reader-weights")
            (source / "audio_encoder").mkdir()
            (source / "audio_encoder/model.safetensors").write_bytes(b"encoder-weights")
            target = root / "cache/vocabulary"
            copy_vocabulary(source, target)
            self.assertEqual((target / "words.json").read_bytes(), (source / "words.json").read_bytes())
            self.assertEqual((target / "prototypes.safetensors").read_bytes(), b"word-vectors")
            self.assertEqual({path.name for path in target.iterdir()}, {"words.json", "prototypes.safetensors"})


if __name__ == "__main__":
    unittest.main()
