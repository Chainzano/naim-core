"""Check checkpoint orchestration on real files without model computation."""
import hashlib
import json
from pathlib import Path
import shutil
import sys
import tarfile
import tempfile
import types
import unittest
from unittest.mock import patch

from speech_candidate_calibration import run_job
from speech_checkpoint import copy_model_files


class Progress:
    rank = 0
    def should_stop(self): return False
    def emit(self, *args, **values): pass
    def report(self, status, **values): self.reported = {"status":status, **values}


class CandidateCalibrationTests(unittest.TestCase):
    def test_selection_uses_complete_calibrated_scores_and_keeps_one_encoder(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); source = root / 'source'; source.mkdir()
            (source / 'audio_encoder').mkdir(); (source / 'audio_encoder/model.safetensors').write_bytes(b'frozen')
            (source / 'reader.safetensors').write_bytes(b'exported')
            (source / 'asr-config.json').write_text('{}')
            checkpoints = []
            for step in [100,200]:
                path = root / f'checkpoint-{step}.safetensors'; path.write_bytes(str(step).encode())
                checkpoints.append({'label':f'step-{step}', 'path':str(path), 'step':step, 'job_id':'training'})
            def restore(job, progress):
                target = Path(job['output_root']) / 'asr'
                copy_model_files(Path(job['base_model_path']), target, progress, True)
                shutil.copyfile(job['training_config']['checkpoint_path'], target / 'reader.safetensors')
                progress.report('completed', artifact_path=str(target))
            def calibrate(job, progress):
                target = Path(job['output_root']) / 'asr'
                copy_model_files(Path(job['base_model_path']), target, progress, True)
                raw = (target / 'reader.safetensors').read_bytes()
                scores = {b'exported':(.10,False), b'100':(.20,True), b'200':(.18,True)}
                score, eligible = scores[raw]
                progress.report('completed', complete=True, artifact_path=str(target), artifact_type='asr',
                    evaluation={'hard_wer':score}, calibration={'eligible':eligible})
            module = types.ModuleType('speech_calibration'); module.run_job = calibrate
            data = types.ModuleType('speech_dataset'); data.digest = lambda path:hashlib.sha256(Path(path).read_bytes()).hexdigest()
            progress = Progress(); output = root / 'output'; output.mkdir()
            job = {'base_model_path':str(source), 'output_root':str(output), 'training_config':{'calibration_checkpoints':checkpoints, 'gpu_ids':['0']}}
            with patch.dict(sys.modules, {'speech_calibration':module, 'speech_dataset':data}), patch('speech_checkpoint.restore', restore):
                run_job(job, progress)
            self.assertEqual(progress.reported['status'], 'completed')
            self.assertEqual(progress.reported['checkpoint_comparison']['selected_step'], 200)
            self.assertEqual((output / 'asr/reader.safetensors').read_bytes(), b'200')
            self.assertEqual((source / 'reader.safetensors').read_bytes(), b'exported')
            self.assertEqual(list(output.rglob('audio_encoder/model.safetensors')), [output / 'asr/audio_encoder/model.safetensors'])
            archive = root / 'result.tar'
            with tarfile.open(archive,'w') as target: target.add(output,arcname='.')
            with tarfile.open(archive) as target: self.assertTrue(all(entry.isfile() or entry.isdir() for entry in target))

    def test_mutable_reader_files_are_never_hard_linked(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); source = root / 'source'; source.mkdir()
            (source / 'reader.safetensors').write_bytes(b'original')
            copy_model_files(source, root / 'copy', Progress(), True)
            (root / 'copy/reader.safetensors').write_bytes(b'changed')
            self.assertEqual((source / 'reader.safetensors').read_bytes(), b'original')


if __name__ == '__main__': unittest.main()
