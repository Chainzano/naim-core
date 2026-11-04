"""Check bounded training rarity, source balance and distributed replay."""
from collections import defaultdict
import unittest

from speech_sampling import EpochWeightedSampler, mixture_weights, sampling_summary, sampling_weights


class WordSamplingTests(unittest.TestCase):
    def setUp(self):
        self.rows = [*[{"dataset_source_name": "mixed", "language": "ru", "text": "частое слово"} for _ in range(9)],
                     {"dataset_source_name": "mixed", "language": "ru", "text": "редкое слово"},
                     *[{"dataset_source_name": "mixed", "language": "en", "text": "same english words"} for _ in range(4)],
                     *[{"dataset_source_name": "other", "language": "ru", "text": "частое слово"} for _ in range(10)]]
        self.sources = [{"name": "mixed", "sampling_weight": .6}, {"name": "other", "sampling_weight": .4}]
        self.config = {"word_sampling_exponent": .5, "word_sampling_max_boost": 4, "word_sampling_languages": ["ru"]}

    def test_rare_words_gain_weight_without_changing_sources_languages_or_english_clips(self):
        before = mixture_weights(self.rows, self.sources)
        after = sampling_weights(self.rows, self.sources, self.config)
        self.assertGreater(after[9], after[0])
        old_mass, new_mass = defaultdict(float), defaultdict(float)
        for row, old, new in zip(self.rows, before, after):
            key = (row["dataset_source_name"], row["language"])
            old_mass[key] += old
            new_mass[key] += new
            self.assertGreaterEqual(new / old, 1 / 4)
            self.assertLessEqual(new / old, 4)
            if row["language"] == "en":
                self.assertEqual(old, new)
        for key in old_mass:
            self.assertAlmostEqual(old_mass[key], new_mass[key], places=14)
        summary = sampling_summary(self.rows, after, self.config)
        self.assertAlmostEqual(sum(row["probability"] for row in summary["probabilities"]), 1)

    def test_disabled_sampling_and_identical_text_keep_uniform_weights(self):
        self.assertIsNone(sampling_weights(self.rows, None, {}))
        self.assertEqual(sampling_weights(self.rows, self.sources, {}), mixture_weights(self.rows, self.sources))
        self.assertEqual(sampling_weights(self.rows, self.sources, {**self.config, "word_sampling_max_boost": 1}),
                         mixture_weights(self.rows, self.sources))
        rows = [{"language": "ru", "text": "одна фраза"} for _ in range(4)]
        self.assertEqual(sampling_weights(rows, None, self.config), [.25] * 4)

    def test_inactive_source_cannot_change_word_counts_or_receive_samples(self):
        original = sampling_weights(self.rows, self.sources, self.config)
        rows = self.rows + [{"dataset_source_name": "disabled", "language": "ru", "text": "редкое " * 100}]
        sources = self.sources + [{"name": "disabled", "sampling_weight": 0}]
        after = sampling_weights(rows, sources, self.config)
        self.assertEqual(original, after[:-1])
        self.assertEqual(after[-1], 0)

    def test_two_ranks_reconstruct_the_same_weighted_epoch_after_resume(self):
        from accelerate.data_loader import BatchSamplerShard
        from torch.utils.data import BatchSampler
        weights = sampling_weights(self.rows, self.sources, self.config)
        def batches(rank, epoch=3):
            sampler = EpochWeightedSampler(weights, 46)
            sampler.set_epoch(epoch)
            return list(BatchSamplerShard(BatchSampler(sampler, 2, drop_last=True), num_processes=2, process_index=rank))
        left, right = batches(0), batches(1)
        sampler = EpochWeightedSampler(weights, 46)
        sampler.set_epoch(3)
        self.assertEqual([value for pair in zip(left, right) for batch in pair for value in batch], list(sampler))
        self.assertEqual(batches(0)[2:], left[2:])
        self.assertEqual(batches(1)[2:], right[2:])
        self.assertNotEqual(batches(0, 4), left)

    def test_invalid_settings_fail_before_sampling(self):
        for values in [{"word_sampling_exponent": True}, {"word_sampling_exponent": float("nan")},
                       {"word_sampling_exponent": 1.1}, {"word_sampling_max_boost": .9},
                       {"word_sampling_max_boost": float("inf")}, {"word_sampling_languages": "ru"},
                       {"word_sampling_languages": ["ru", "ru"]}, {"word_sampling_languages": ["RU"]}]:
            with self.subTest(values=values), self.assertRaises(ValueError):
                sampling_weights(self.rows, self.sources, {**self.config, **values})
        with self.assertRaisesRegex(ValueError, "positive-probability"):
            sampling_weights(self.rows, self.sources, {**self.config, "word_sampling_languages": ["de"]})
        with self.assertRaisesRegex(ValueError, "nonempty"):
            sampling_weights([], None, self.config)


if __name__ == "__main__":
    unittest.main()
