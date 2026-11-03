"""Check acoustic transfer, isolation, complete shards and unchanged model tensors."""
import json
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

import numpy as np
import torch

from speech_feature_transfer import collator, options, similarity_loss
from speech_teacher_features import cache_capacity, extract, metadata_budget, selected_rows, TeacherFeaturesDataset


class FeatureTransferTests(unittest.TestCase):
    def test_similarity_matches_rotated_wider_space_and_detaches_teacher(self):
        student = torch.randn(1, 9, 3, requires_grad=True)
        rotation = torch.linalg.qr(torch.randn(5, 5)).Q
        teacher = (torch.cat([student.detach(), torch.zeros(1, 9, 2)], -1) @ rotation).requires_grad_(True)
        self.assertLess(similarity_loss(student, teacher, torch.tensor([9]), torch.tensor([9]), torch.tensor([True])).item(), 1e-10)
        different = torch.randn(1, 7, 5, requires_grad=True)
        loss = similarity_loss(student, different, torch.tensor([9]), torch.tensor([7]), torch.tensor([True]), 5)
        loss.backward()
        self.assertGreater(loss.item(), 0)
        self.assertGreater(student.grad.abs().sum().item(), 0)
        self.assertIsNone(different.grad)

    def test_padding_and_unselected_language_do_not_affect_loss(self):
        student = torch.randn(2, 9, 3)
        teacher = torch.randn(2, 8, 5)
        lengths, target_lengths, selected = torch.tensor([4, 9]), torch.tensor([3, 8]), torch.tensor([True, False])
        expected = similarity_loss(student, teacher, lengths, target_lengths, selected)
        student[0, 4:] = float('nan'); teacher[0, 3:] = float('nan')
        student[1] = float('nan'); teacher[1] = float('nan')
        self.assertEqual(similarity_loss(student, teacher, lengths, target_lengths, selected), expected)
        with self.assertRaises(ValueError):
            similarity_loss(student, teacher, lengths, target_lengths, torch.tensor([False, True]))

    def test_invalid_settings_and_lengths_fail(self):
        for values in [{'teacher_feature_weight': True}, {'teacher_feature_weight': 1},
                       {'teacher_feature_points': 257}, {'teacher_feature_languages': [[]]},
                       {'teacher_feature_languages': ['ru', 'ru']}, {'teacher_feature_weight': float('nan')}]:
            with self.assertRaises(ValueError): options(values)
        x = torch.ones(1, 3, 2)
        for lengths in [torch.tensor([0]), torch.tensor([4]), torch.tensor([1.5])]:
            with self.assertRaises(ValueError):
                similarity_loss(x, x, lengths, torch.tensor([3]), torch.tensor([True]))

    def test_collator_keeps_existing_fields_and_missing_languages(self):
        rows = [{'text': 'one'}, {'text': 'two', 'teacher_features': torch.ones(3, 5)}]
        batch = collator(lambda rows: {'labels': torch.tensor([1, 2]), 'existing': 'retained'})(rows)
        self.assertEqual(batch['existing'], 'retained')
        self.assertEqual(batch['teacher_feature_selected'].tolist(), [False, True])
        self.assertEqual(batch['teacher_feature_lengths'].tolist(), [0, 3])
        self.assertEqual(batch['teacher_features'].shape, (2, 3, 5))
        self.assertEqual(batch['teacher_features'][0].sum(), 0)

    def fixtures(self, root):
        rows = [{'audio_path': str(root / str(index)), 'language': 'ru', 'text': 'текст',
                 'sha256': str(index + 1) * 64, 'pcm_sha256': str(index + 4) * 64} for index in range(3)]
        metadata = {'dataset_id': 'a' * 64, 'teacher_model_id': 'b' * 64, 'languages': ['ru']}
        return rows, metadata

    def test_real_shards_roundtrip_full_coverage_and_language_isolation(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory); rows, metadata = self.fixtures(root)
            report = extract(rows, lambda audio: torch.ones(len(audio), 4), root / 'features', metadata,
                             max_output_bytes=4 * 1024 ** 2, read_audio=lambda path: np.ones(3, dtype=np.float32), shard_bytes=24)
            self.assertEqual(report['rows'], 3)
            self.assertEqual(len(list((root / 'features').glob('*.safetensors'))), 3)
            dataset = TeacherFeaturesDataset([{'labels': [1]}] * 3, rows, root / 'features', metadata['dataset_id'], {'ru'})
            for row in dataset:
                self.assertTrue(torch.equal(row['teacher_features'], torch.ones(3, 4)))
            row = {**rows[0], 'language': 'en', 'sha256': 'f' * 64}
            mixed = TeacherFeaturesDataset([{}, {}], [row, rows[1]], root / 'features', metadata['dataset_id'], {'ru'}, training_rows=rows)
            self.assertNotIn('teacher_features', mixed[0])
            self.assertIn('teacher_features', mixed[1])
            with self.assertRaises(ValueError): TeacherFeaturesDataset([{}] * 3, rows, root / 'features', 'c' * 64, {'ru'})
            with self.assertRaises(ValueError): TeacherFeaturesDataset([{}] * 3, rows, root / 'features', metadata['dataset_id'], {'en'})
            self.assertEqual(len(selected_rows(rows, ['ru'])), 3)
            with self.assertRaises(ValueError): selected_rows(rows, ['en'])

    def test_cancelled_extraction_never_claims_complete(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory); rows, metadata = self.fixtures(root)
            progress = Mock(); progress.should_stop.return_value = True
            with self.assertRaises(InterruptedError):
                extract(rows, Mock(), root / 'features', metadata, max_output_bytes=4 * 1024 ** 2, progress=progress)
            self.assertFalse((root / 'features/teacher-features.json').exists())

    def test_distinct_recordings_keep_exact_features_across_shard_boundaries(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory); rows, metadata = self.fixtures(root)
            for limit, shards in [(24, 3), (48, 2), (256, 1)]:
                target = root / str(limit)
                extract(rows, lambda audio: torch.as_tensor(audio)[:, None].repeat(1, 4), target, metadata,
                        max_output_bytes=4 * 1024 ** 2, read_audio=lambda path: np.full(3, int(Path(path).name) + 1, dtype=np.float32), shard_bytes=limit)
                self.assertEqual(len(list(target.glob('*.safetensors'))), shards)
                dataset = TeacherFeaturesDataset([{}] * 3, rows, target, metadata['dataset_id'], {'ru'})
                for index in range(3):
                    self.assertTrue(torch.equal(dataset[index]['teacher_features'], torch.full((3, 4), index + 1)))

    def test_teacher_cache_rejects_unverified_shards_and_outside_rows(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory); rows, metadata = self.fixtures(root)
            target = root / 'features'
            extract(rows, lambda audio: torch.ones(3, 4), target, metadata,
                    max_output_bytes=4 * 1024 ** 2, read_audio=lambda path: np.ones(3, dtype=np.float32))
            with self.assertRaises(ValueError):
                TeacherFeaturesDataset([{}], [{**rows[0], 'sha256': 'f' * 64}], target,
                                       metadata['dataset_id'], {'ru'}, training_rows=rows)
            path = target / 'teacher-features.json'
            changed = json.loads(path.read_text())
            changed['files'] = [entry for entry in changed['files'] if not entry['path'].endswith('.safetensors')]
            path.write_text(json.dumps(changed))
            with self.assertRaises(ValueError):
                TeacherFeaturesDataset([{}] * 3, rows, target, metadata['dataset_id'], {'ru'})

    def test_workspace_allocation_keeps_views_and_framework_headroom(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory); views = root / 'record-views'; views.mkdir()
            (views / 'train.jsonl').write_bytes(b'x' * 2000)
            value = {'output_root': directory}
            with patch.dict('os.environ', {'NAIM_EXECUTOR_WORKSPACE_BYTES': str(2 * 1024 ** 3)}):
                self.assertEqual(cache_capacity(value, 3), 1024 ** 3 - 2000)
            for allocation in ['0', '-1', 'True', '1.5', 'nan', str(1024 ** 3)]:
                with patch.dict('os.environ', {'NAIM_EXECUTOR_WORKSPACE_BYTES': allocation}):
                    with self.assertRaises(ValueError): cache_capacity(value, 3)

    def test_capacity_stops_before_excess_payload_or_complete_marker(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory); rows, metadata = self.fixtures(root); target = root / 'features'
            limit = metadata_budget(len(rows)) + 60
            with self.assertRaisesRegex(ValueError, 'capacity reached'):
                extract(rows, lambda audio: torch.ones(3, 4), target, metadata,
                        max_output_bytes=limit, read_audio=lambda path: np.ones(3, dtype=np.float32), shard_bytes=24)
            self.assertFalse((target / 'teacher-features.json').exists())
            self.assertLessEqual(sum(p.stat().st_size for p in target.iterdir()), limit)
            self.assertLessEqual(len(list(target.glob('*.safetensors'))), 1)

    def test_invalid_capacity_is_rejected_without_writing(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory); rows, metadata = self.fixtures(root)
            for index, limit in enumerate([True, 0, -1, float('nan'), metadata_budget(len(rows))]):
                target = root / str(index)
                with self.assertRaises(ValueError):
                    extract(rows, Mock(), target, metadata, max_output_bytes=limit)
                self.assertFalse(target.exists())

    def test_language_filter_does_not_open_unselected_audio(self):
        from audio_ctc import load_manifest
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory); path = root / 'train.jsonl'
            path.write_text('\n'.join(json.dumps({'audio_path': code + '.wav', 'language': code, 'text': code}) for code in ['en', 'ru']))
            with patch('soundfile.info', return_value=Mock(frames=16000, samplerate=16000, duration=1)) as info:
                rows = load_manifest(path, languages=['ru'])
            self.assertEqual([row['language'] for row in rows], ['ru'])
            self.assertEqual(info.call_count, 1)
            self.assertEqual(info.call_args.args[0].name, 'ru.wav')

    def test_manifest_exposes_train_only_cache_and_zero_default_loss(self):
        from executors.speech_manifest import build
        from executor_runtime import validate_manifest
        text = Path(__file__).resolve().parents[2].joinpath('controller/src/training/training_workflow_catalog.inc').read_text()
        catalogue = json.loads(text[text.index('(') + 1:text.rindex(')CATALOG')])
        manifest = build('example.invalid/runtime@sha256:' + 'a' * 64, catalogue)
        validate_manifest(manifest)
        action = next(item for item in manifest['operations'] if item['id'] == 'teacher_features')
        self.assertEqual(next(port for port in action['inputs'] if port['key'] == 'dataset')['splits'], ['train'])
        self.assertNotIn('max_minutes', action['parameters']['properties'])
        self.assertEqual(action['resources']['disk_usage']['input_multiplier'], 0)
        self.assertEqual(action['resources']['min_disk_mb'] * 1024 ** 2, 64 * 1024 ** 3)
        self.assertEqual(action['resources']['disk_usage']['temporary_bytes'], 64 * 1024 ** 3)
        train = next(item for item in manifest['operations'] if item['id'] == 'train')
        self.assertEqual(train['parameters']['properties']['teacher_feature_weight']['default'], 0)
        self.assertTrue(next(port for port in train['inputs'] if port['key'] == 'teacher_features')['required'] is False)

    def test_real_reader_has_no_new_tensors_or_inference_outputs(self):
        from audio_ctc import CTCReader
        vocabulary = SimpleNamespace(decoder='subword', size=5)
        def encoder():
            value = torch.nn.Linear(3, 3)
            value.config = SimpleNamespace(hidden_size=3, output_proj_dims=3)
            return value
        config = {'decoder': 'subword', 'reader_layers': 0, 'reader_hidden_size': 4}
        control = CTCReader(encoder(), vocabulary, config)
        transferred = CTCReader(encoder(), vocabulary, {**config, 'teacher_feature_weight': .1, 'teacher_feature_languages': ['ru']})
        transferred.load_state_dict(control.state_dict(), strict=True)
        features = torch.randn(2, 6, 3); mask = torch.ones(2, 6, dtype=torch.bool)
        self.assertIn('teacher_hidden', transferred(cached_features=features, cached_mask=mask))
        self.assertNotIn('teacher_hidden', control(cached_features=features, cached_mask=mask))
        control.eval(); transferred.eval()
        left = control(cached_features=features, cached_mask=mask)
        right = transferred(cached_features=features, cached_mask=mask)
        self.assertEqual(left.keys(), right.keys())
        self.assertTrue(torch.equal(left['logits'], right['logits']))


if __name__ == '__main__':
    unittest.main()
