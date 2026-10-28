"""Check reference retention gradients, language scope and vocabulary alignment."""
from types import SimpleNamespace
import copy
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import torch

from speech_retention import ReferenceRetention, RetentionDataset, aligned_vocabulary, distribution_loss, options, retention_collator


class RetentionTests(unittest.TestCase):
    def test_cached_reference_freezes_encoder_before_checking_its_identity(self):
        vocabulary = SimpleNamespace(decoder="word_embeddings", words=["one", "two"])

        class Reader(torch.nn.Module):
            def __init__(self, encoder, vocabulary, config):
                super().__init__()
                self.encoder = encoder
                self.register_buffer("prototypes", torch.eye(2))

        candidate = Reader(torch.nn.Linear(2, 2), vocabulary, {})
        candidate.encoder.requires_grad_(False)
        reference_encoder = copy.deepcopy(candidate.encoder).requires_grad_(True)
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "asr-config.json").write_text(json.dumps({"decoder": "word_embeddings"}))
            (root / "preprocessor_config.json").write_text('{"sample_rate":16000}')
            config = {"reference_retention_weight": .1, "reference_retention_languages": ["en"],
                      "initial_reader_path": str(root), "reference_retention_sha256": "reference"}
            with patch("audio_ctc.load_encoder", return_value=reference_encoder), patch("audio_ctc.CTCReader", Reader), \
                    patch("audio_ctc.Vocabulary", return_value=vocabulary), patch("audio_ctc.initialize_reader"):
                reference = ReferenceRetention(root, candidate, vocabulary, config, "cpu", cached=True)
                self.assertFalse(any(value.requires_grad for value in reference.model.parameters()))
                self.assertFalse(reference.model.training)
                with torch.no_grad():
                    reference_encoder.weight.add_(1)
                with self.assertRaisesRegex(ValueError, "cached features"):
                    ReferenceRetention(root, candidate, vocabulary, config, "cpu", cached=True)

    def test_reference_targets_reduce_loss_and_penalize_extra_classes(self):
        candidate = torch.nn.Parameter(torch.zeros(1, 2, 4))
        reference = torch.tensor([[[0., 4., 0.], [4., 0., 0.]]], requires_grad=True)
        lengths = torch.tensor([2])
        optimizer = torch.optim.SGD([candidate], lr=.5)
        initial = distribution_loss(candidate, reference, lengths, 2).item()
        for _ in range(10):
            optimizer.zero_grad()
            loss = distribution_loss(candidate, reference, lengths, 2)
            loss.backward()
            self.assertIsNone(reference.grad)
            self.assertTrue((candidate.grad[:, :, 3] > 0).all())
            optimizer.step()
        self.assertLess(distribution_loss(candidate, reference, lengths, 2).item(), initial)

    def test_padding_does_not_change_loss_or_receive_gradient(self):
        candidate = torch.tensor([[[1., 2., 0.], [100., -100., 10.]]], requires_grad=True)
        reference = torch.tensor([[[2., 1., 0.], [-200., 200., 0.]]])
        loss = distribution_loss(candidate, reference, torch.tensor([1]), 2)
        expected = distribution_loss(candidate[:, :1], reference[:, :1], torch.tensor([1]), 2)
        self.assertTrue(torch.equal(loss, expected))
        loss.backward()
        self.assertTrue(torch.equal(candidate.grad[:, 1], torch.zeros(1, 3)))
        with self.assertRaises(ValueError):
            distribution_loss(candidate, reference, torch.tensor([3]), 2)

    def test_extended_dictionary_keeps_reference_ids_and_rejects_reordering(self):
        reference = SimpleNamespace(decoder="word_embeddings", words=["<unk>", "hello", "world"])
        candidate = SimpleNamespace(decoder="word_embeddings", words=[*reference.words, "привет"])
        aligned_vocabulary(candidate, reference)
        candidate.words[1:3] = ["world", "hello"]
        with self.assertRaises(ValueError):
            aligned_vocabulary(candidate, reference)
        with self.assertRaises(ValueError):
            aligned_vocabulary(SimpleNamespace(decoder="subword"), reference)

    def test_subword_reference_requires_the_same_tokenizer(self):
        def vocabulary(value):
            return SimpleNamespace(decoder="subword", processor=SimpleNamespace(serialized_model_proto=lambda: value))
        aligned_vocabulary(vocabulary(b"same"), vocabulary(b"same"))
        with self.assertRaises(ValueError):
            aligned_vocabulary(vocabulary(b"different"), vocabulary(b"same"))

    def test_language_selection_does_not_mutate_samples_or_select_validation(self):
        samples = [{"labels": [1]}, {"labels": [2]}, {"labels": [3]}]
        rows = [{"language": "en-US"}, {"language": "ru"}, {"language": "EN_us"}]
        data = RetentionDataset(samples, rows, {"en"})
        collate = retention_collator(lambda batch: {"labels": [row["labels"] for row in batch]})
        result = collate([data[i] for i in range(3)])
        self.assertEqual(result["reference_retention"].tolist(), [True, False, True])
        self.assertEqual(result["labels"], [[1], [2], [3]])
        self.assertNotIn("reference_retention", samples[0])
        self.assertEqual(collate(samples)["reference_retention"].tolist(), [False, False, False])
        with self.assertRaises(ValueError):
            RetentionDataset(samples, rows[:1], {"en"})
        with self.assertRaises(ValueError):
            RetentionDataset(samples, rows, {"de"})

    def test_invalid_retention_settings_fail_before_loading_a_reference(self):
        self.assertEqual(options({}), (0., 2., set()))
        self.assertEqual(options({"reference_retention_weight": .2, "reference_retention_languages": ["en"]}), (.2, 2., {"en"}))
        for invalid in [{"reference_retention_weight": True}, {"reference_retention_weight": float("nan")},
                        {"reference_retention_temperature": 0}, {"reference_retention_weight": .2},
                        {"reference_retention_languages": [{}]}, {"reference_retention_languages": ["en", "en"]},
                        {"reference_retention_languages": ["auto"]}]:
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                options(invalid)
        with self.assertRaisesRegex(ValueError, "checked reference"):
            ReferenceRetention(None, None, None, {"reference_retention_weight": .1,
                               "reference_retention_languages": ["en"]}, "cpu")


if __name__ == "__main__":
    unittest.main()
