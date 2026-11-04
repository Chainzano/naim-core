"""Check zero-start learned word scores, strict recovery and dictionary extension."""
import json
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest

import torch
from safetensors.torch import save_file

from audio_ctc import CTCReader, Vocabulary, initialize_reader
from speech_word_correction import continue_rank, rank


class WordCorrectionTests(unittest.TestCase):
    def reader(self, root, count=0, extra=0):
        root.mkdir(exist_ok=True)
        words = ['<unk>', 'чай', 'кофе', 'вода'] + ['новый' + str(index) for index in range(extra)]
        torch.manual_seed(17)
        vectors = torch.nn.functional.normalize(torch.randn(len(words), 3), dim=-1)
        (root / 'words.json').write_text(json.dumps(words))
        save_file({'prototypes': vectors}, root / 'prototypes.safetensors')
        encoder = torch.nn.Linear(3, 3)
        encoder.config = SimpleNamespace(hidden_size=3, output_proj_dims=3)
        config = {'decoder': 'word_embeddings', 'reader_layers': 0, 'reader_hidden_size': 4,
                  'word_correction_rank': count, 'seed': 46}
        model = CTCReader(encoder, Vocabulary(root, 'word_embeddings'), config)
        return model, config

    def test_zero_correction_is_exact_and_keeps_default_random_stream(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            plain, _ = self.reader(root / 'plain')
            expected_rng = torch.random.get_rng_state().clone()
            corrected, _ = self.reader(root / 'corrected', 2)
            self.assertTrue(torch.equal(torch.random.get_rng_state(), expected_rng))
            for name, tensor in plain.state_dict().items():
                self.assertTrue(torch.equal(tensor, corrected.state_dict()[name]), name)
            features, mask = torch.randn(2, 7, 3), torch.ones(2, 7, dtype=torch.bool)
            self.assertTrue(torch.equal(plain(cached_features=features, cached_mask=mask)['logits'],
                                        corrected(cached_features=features, cached_mask=mask)['logits']))
            self.assertTrue(torch.equal(plain.prototypes, corrected.prototypes))

    def test_correction_learns_word_scores_and_keeps_blank_column(self):
        with tempfile.TemporaryDirectory() as directory:
            model, _ = self.reader(Path(directory), 2)
            features, mask = torch.randn(1, 7, 3), torch.ones(1, 7, dtype=torch.bool)
            before = model(cached_features=features, cached_mask=mask)['logits'].detach()
            optimizer = torch.optim.SGD(model.word_correction.parameters(), lr=.1)
            optimizer.zero_grad()
            loss = -model(cached_features=features, cached_mask=mask)['logits'][..., 2].mean()
            loss.backward(); optimizer.step()
            after = model(cached_features=features, cached_mask=mask)['logits'].detach()
            self.assertTrue(torch.equal(before[..., 0], after[..., 0]))
            self.assertFalse(torch.equal(before[..., 2], after[..., 2]))
            self.assertGreater(model.word_correction[1].weight.grad.abs().sum(), 0)

    def test_exported_corrected_weights_reload_and_reject_missing_factors(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            model, config = self.reader(root / 'original', 2)
            torch.nn.init.normal_(model.word_correction[1].weight, std=.01)
            state = {name: tensor for name, tensor in model.state_dict().items() if not name.startswith('encoder.')}
            path = root / 'reader.safetensors'; save_file(state, path)
            restored, _ = self.reader(root / 'restored', 2)
            initialize_reader(restored, path, {**config, 'initial_word_correction_rank': 2})
            features, mask = torch.randn(1, 5, 3), torch.ones(1, 5, dtype=torch.bool)
            self.assertTrue(torch.equal(model(cached_features=features, cached_mask=mask)['logits'],
                                        restored(cached_features=features, cached_mask=mask)['logits']))
            del state['word_correction.1.weight']; save_file(state, path)
            with self.assertRaises(ValueError): initialize_reader(restored, path, config)
            del state['word_correction.0.weight']; save_file(state, path)
            with self.assertRaises(ValueError): initialize_reader(restored, path, config)

    def test_declared_base_reader_can_add_only_zero_start_correction(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            base, _ = self.reader(root / 'base')
            path = root / 'reader.safetensors'; save_file(base.state_dict(), path)
            new, config = self.reader(root / 'new', 2)
            initialize_reader(new, path, {**config, 'initial_word_correction_rank': 0})
            new.word_correction[1].weight.data.fill_(1)
            with self.assertRaises(ValueError):
                initialize_reader(new, path, {**config, 'initial_word_correction_rank': 0})

    def test_extended_dictionary_keeps_trained_rows_and_zero_new_rows(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            model, config = self.reader(root / 'base', 2)
            torch.nn.init.normal_(model.word_correction[1].weight, std=.01)
            path = root / 'reader.safetensors'; save_file(model.state_dict(), path)
            extended, _ = self.reader(root / 'extended', 2, extra=2)
            # Extension must preserve the original normalized prototype prefix.
            extended.prototypes[:len(model.prototypes)] = model.prototypes
            initialize_reader(extended, path, {**config, 'vocabulary_policy': 'extend'})
            self.assertTrue(torch.equal(extended.word_correction[1].weight[:4], model.word_correction[1].weight))
            self.assertEqual(torch.count_nonzero(extended.word_correction[1].weight[4:]), 0)

    def test_rank_resolution_preserves_saved_shape_and_rejects_invalid_options(self):
        saved = {'decoder': 'word_embeddings', 'word_correction_rank': 16}
        config = {'decoder': 'word_embeddings', 'word_correction_rank': 0}
        continue_rank(config, saved)
        self.assertEqual(config['word_correction_rank'], 16)
        self.assertEqual(config['initial_word_correction_rank'], 16)
        with self.assertRaises(ValueError): continue_rank({'decoder': 'word_embeddings', 'word_correction_rank': 8}, saved)
        for value in [True, -1, 65, 1.5]:
            with self.assertRaises(ValueError): rank({'decoder': 'word_embeddings', 'word_correction_rank': value})
        with self.assertRaises(ValueError): rank({'decoder': 'subword', 'word_correction_rank': 2})

    def test_subword_body_initialization_does_not_copy_word_correction(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            previous, _ = self.reader(root / 'word', 2)
            path = root / 'reader.safetensors'; save_file(previous.state_dict(), path)
            encoder = torch.nn.Linear(3, 3)
            encoder.config = SimpleNamespace(hidden_size=3, output_proj_dims=3)
            config = {'decoder': 'subword', 'reader_layers': 0, 'reader_hidden_size': 4, 'reader_initialization': 'body'}
            model = CTCReader(encoder, SimpleNamespace(decoder='subword', size=7), config)
            initial_head = model.head.weight.detach().clone()
            initialize_reader(model, path, config)
            self.assertIsNone(model.word_correction)
            self.assertTrue(torch.equal(initial_head, model.head.weight))
            self.assertTrue(torch.equal(model.reader[1].weight, previous.reader[1].weight))


if __name__ == '__main__':
    unittest.main()
