"""Exercise independent speech checks with real audio and immutable sources."""
import hashlib
import json
from pathlib import Path
import unittest

import numpy as np
import soundfile as sf

from executor_sdk import artifact, checksum
from executors.speech_inputs import confirmation
from progress import atomic_json
import speech_input_workflow_tests as fixtures


class ConfirmationTests(unittest.TestCase):
    setUp = fixtures.InputWorkflowTests.setUp

    def dataset(self, name, partitions):
        root = self.root / name
        root.mkdir()
        splits = {}
        for split, records in partitions.items():
            rows = []
            for index, spec in enumerate(records):
                amplitude, text, speaker = spec
                audio = root / f'{split}-{index}.wav'
                sf.write(audio, np.full(1600, amplitude, dtype=np.float32), 16000, subtype='PCM_16')
                pcm, _ = sf.read(audio, dtype='float32', always_2d=True)
                rows.append({'audio_path': audio.name, 'text': text, 'language': 'ru' if name == 'russian' else 'en',
                             'source': name, 'source_id': str(index), 'speaker_id': speaker,
                             'sha256': checksum(audio), 'pcm_sha256': hashlib.sha256(pcm.tobytes()).hexdigest(),
                             'duration_seconds': .1, 'sample_rate': 16000})
            (root / f'{split}.jsonl').write_text(''.join(json.dumps(row) + '\n' for row in rows))
            splits[split] = len(rows)
        atomic_json(root / 'words.json', ['<unk>', 'training-word'])
        atomic_json(root / 'dataset-version.json', {'version': name, 'format': 'naim-speech-dataset-v1',
                    'quality': {'valid': True}, 'files': artifact('dataset', root)['files']})
        return artifact('dataset', root, format='naim-speech-dataset-v1', splits=splits,
                        native_manifest_sha256=checksum(root / 'dataset-version.json'))

    def value(self):
        previous = self.dataset('previous', {
            'train': [(.125, 'original training words', 'known-speaker')],
            'regression-test': [(.25, 'old regression words', None)]})
        # Preserve the int16 identity used by older corpus preparation. The new
        # candidate records carry float32 identities for the same samples.
        manifest = Path(previous['path']) / 'train.jsonl'
        row = json.loads(manifest.read_text())
        row['pcm_sha256'] = hashlib.sha256(np.full((1600, 1), 4096, dtype='<i2').tobytes()).hexdigest()
        manifest.write_text(json.dumps(row) + '\n')
        marker = Path(previous['path']) / 'dataset-version.json'
        metadata = json.loads(marker.read_text())
        metadata['files'] = [item for item in artifact('dataset', Path(previous['path']))['files'] if item['path'] != marker.name]
        atomic_json(marker, metadata)
        previous = artifact('dataset', Path(previous['path']), format='naim-speech-dataset-v1', splits=previous['splits'],
                            native_manifest_sha256=checksum(marker))
        english = self.dataset('english', {'test': [
            (.3, 'new words with old speaker', 'known-speaker'),
            (.31, 'old regression words', 'new-speaker'),
            (.125, 'new words with old audio', 'another-speaker'),
            (.4, 'fresh English one', 'speaker-one'),
            (.5, 'fresh English two', 'speaker-two'),
            (.4, 'different words with duplicate audio', 'speaker-three')]})
        russian = self.dataset('russian', {'test': [(.6, 'новая речь один', None), (.7, 'новая речь два', None)]})
        return {'output_root': str(self.output), 'node_name': 'store01', 'job_id': 'confirmation', 'assignment_id': 1,
                'inputs': {'candidates': [english, russian], 'exclude': [previous]},
                'parameters': {'version': 'fresh-test', 'languages': ['en', 'ru'],
                               'min_recordings_per_language': 2, 'max_recordings_per_language': 100,
                               'max_recordings_per_speaker': 1, 'sample_seed': 42}}

    def test_prior_partitions_and_pcm_formats_are_excluded_without_invented_speakers(self):
        value = self.value()
        output = confirmation(value)
        root = Path(output['path'])
        quality = output['inspection']
        self.assertEqual(output['splits'], {'train': 0, 'validation': 0, 'test': 4})
        self.assertEqual(quality['exclusions']['speaker_id'], 1)
        self.assertEqual(quality['exclusions']['text'], 1)
        self.assertEqual(quality['exclusions']['prior_or_duplicate_pcm'], 2)
        self.assertEqual(quality['excluded_dataset_ids'], [value['inputs']['exclude'][0]['sha256']])
        self.assertFalse(quality['speaker_separation_verified'])
        self.assertTrue(quality['pcm_overlap_verified'])
        self.assertEqual(quality['language_coverage']['ru']['known_speakers'], 0)
        rows = [json.loads(line) for line in (root / 'test.jsonl').read_text().splitlines()]
        self.assertTrue(all(row['speaker_id'] is None for row in rows if row['language'] == 'ru'))
        self.assertEqual((root / 'train.jsonl').read_text(), '')
        self.assertEqual((root / 'validation.jsonl').read_text(), '')
        self.assertEqual(json.loads((root / 'words.json').read_text()), ['<unk>', 'training-word'])
        self.assertEqual(len(output['dependency_bindings']), 2)
        self.assertFalse((root / 'audio').exists())

    def test_bounded_selection_is_repeatable_after_input_order_changes(self):
        value = self.value()
        value['parameters'].update(min_recordings_per_language=1, max_recordings_per_language=1)
        first = confirmation(value)
        other = self.root / 'repeat'
        other.mkdir()
        value['inputs']['candidates'].reverse()
        second = confirmation({**value, 'output_root': str(other)})
        self.assertEqual((Path(first['path']) / 'test.jsonl').read_bytes(),
                         (Path(second['path']) / 'test.jsonl').read_bytes())
        self.assertEqual(first['splits']['test'], 2)

    def test_insufficient_unseen_data_is_not_published(self):
        value = self.value()
        value['parameters']['min_recordings_per_language'] = 3
        with self.assertRaisesRegex(ValueError, 'Connect more unseen test recordings'):
            confirmation(value)
        self.assertFalse((self.output / 'speech').exists())

    def test_another_previous_check_is_also_excluded(self):
        value = self.value()
        old_check = self.dataset('old-check', {'test': [(.6, 'новая речь один', None)]})
        value['inputs']['exclude'].append(old_check)
        with self.assertRaisesRegex(ValueError, 'Connect more unseen test recordings'):
            confirmation(value)
        self.assertFalse((self.output / 'speech').exists())
        value['inputs']['exclude'].append(old_check)
        with self.assertRaisesRegex(ValueError, 'each prior speech dataset once'):
            confirmation(value)

    def test_invalid_recording_limits_are_rejected(self):
        value = self.value()
        for maximum in [0, True, 1.5, 1]:
            with self.subTest(maximum=maximum), self.assertRaisesRegex(ValueError, 'recording limits'):
                confirmation({**value, 'parameters': {**value['parameters'], 'max_recordings_per_language': maximum}})


if __name__ == '__main__':
    unittest.main()
