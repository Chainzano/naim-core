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

from progress import Progress as RuntimeProgress
from speech_candidate_calibration import CandidateProgress, run_job
from speech_checkpoint import copy_model_files


class Progress:
    rank = 0
    def should_stop(self): return False
    def emit(self, *args, **values): pass
    def verification_progress(self, *args): pass
    def report(self, status, **values): self.reported = {"status":status, **values}


class CandidateCalibrationTests(unittest.TestCase):
    def test_saved_recordings_reject_changed_runtime_and_corrupt_content(self):
        from calibration_records import CalibrationRecords
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            for name in ["first", "changed", "corrupt", "partial"]: (root / name).mkdir()
            row = {"text": "hello", "language": "en", "audio_path": "speech.wav"}
            record = {"reference": "hello", "hypothesis": "hello", "language": "en", "subset": "unspecified",
                      "score_id": hashlib.sha256(b"speech.wav").hexdigest()}
            with CalibrationRecords(root / "first", "runtime-and-inputs") as journal:
                journal.write(0, [record])
            with CalibrationRecords(root / "changed", "different-runtime", root / "first") as journal:
                self.assertIsNone(journal.read(0, row, 1))
            path = root / "first/calibration-records.jsonl"
            original = path.read_text()
            path.write_bytes(original.encode() + b'{"interrupted":"\xd0')
            with CalibrationRecords(root / "partial", "runtime-and-inputs", root / "first") as journal:
                self.assertEqual(journal.read(0, row, 1), [record])
                self.assertIsNone(journal.read(1, row, 1))
            path.write_text(original.replace('"hypothesis": "hello"', '"hypothesis": "changed"'))
            with CalibrationRecords(root / "corrupt", "runtime-and-inputs", root / "first") as journal:
                with self.assertRaisesRegex(ValueError, "checksum"):
                    journal.read(0, row, 1)

    def test_stopped_registered_calibration_does_not_export_an_incomplete_model(self):
        from executors.speech import main
        with tempfile.TemporaryDirectory() as temp:
            value = {"operation": "calibrate", "inputs": {"model": {}, "dataset": {}},
                     "resources": {"gpu_ids": ["test-device"]}, "output_root": temp}
            job = {"output_root": str(Path(temp) / "native"), "training_config": {}}
            with (patch("executors.speech.request", return_value=value),
                  patch("executors.speech.cuda"), patch("executors.speech.checked_input", return_value={}),
                  patch("executors.speech.native_job", return_value=job),
                  patch("executors.speech.FrameworkProgress", return_value=Progress()),
                  patch("speech_candidate_calibration.run_job", side_effect=lambda job, progress: progress.report("stopped", complete=False)),
                  patch("executors.speech.model_output") as export):
                with self.assertRaisesRegex(InterruptedError, "resume its saved checks"):
                    main()
                export.assert_not_called()

    def test_partial_candidate_resumes_only_unchecked_recordings(self):
        import torch
        from speech_calibration import run_job as calibrate
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); source = root / "source"; source.mkdir()
            (source / "reader.safetensors").write_bytes(b"reader")
            (source / "audio_encoder").mkdir()
            (source / "audio_encoder/model.safetensors").write_bytes(b"encoder")
            (source / "asr-config.json").write_text('{"ctc_blank_logit_bias":0}')
            manifest = root / "validation.jsonl"; manifest.write_text("fixed development data")
            rows = [{"audio_path": str(index) + ".wav", "language": "en", "text": "hello", "subset": "dev"} for index in range(3)]
            calls = []
            progress = Progress(); progress.stop = False
            progress.should_stop = lambda: progress.stop
            def transcribe(audio, *args, **kwargs):
                calls.append(audio)
                if len(calls) == 2: progress.stop = True
                return {"text": "hello", "_ctc_scores": {"blank": torch.tensor([0.]),
                    "spoken": torch.tensor([1.]), "tokens": torch.tensor([1])}}
            engine = types.SimpleNamespace(config={"ctc_blank_logit_bias": 0}, device="cpu",
                model=types.SimpleNamespace(encoder=object()), vocabulary=types.SimpleNamespace(decode=lambda _: "hello"),
                transcribe=transcribe)
            job = {"base_model_path": str(source), "dataset_source": str(manifest), "output_root": str(root / "first"),
                   "training_config": {"selection_subsets": ["dev"], "blank_bias_candidates": [0]}}
            Path(job["output_root"]).mkdir()
            with (patch("asr_server.SpeechEngine", return_value=engine),
                  patch("audio_ctc.load_manifest", return_value=rows), patch("audio_ctc.read_audio", side_effect=lambda path: [path]),
                  patch("model_artifact.model_quantization", return_value="none")):
                calibrate(job, progress)
                self.assertEqual(progress.reported["status"], "stopped")
                resumed = {**job, "output_root": str(root / "second"), "training_config": {
                    **job["training_config"], "calibration_resume_root": job["output_root"]}}
                Path(resumed["output_root"]).mkdir()
                finished = Progress()
                calibrate(resumed, finished)
            self.assertEqual(len(calls), 3)
            self.assertEqual(finished.reported["status"], "completed")
            self.assertEqual(finished.reported["evaluation"]["subsets"]["dev"]["clips"], 3)
            self.assertFalse((root / "second/scores").exists())

    def test_copy_preserves_matching_punctuation_and_invalidates_only_the_derived_mismatch(self):
        from speech_dataset import digest
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); source = root / "source"; source.mkdir()
            (source / "words.json").write_text('["<unk>", "hello"]')
            (source / "reader.safetensors").write_bytes(b"trained reader")
            (source / "punctuation").mkdir()
            (source / "punctuation/head.safetensors").write_bytes(b"punctuation weights")
            original = digest(source / "words.json")
            (source / "punctuation/config.json").write_text(json.dumps({"vocabulary_sha256":original}))
            copy_model_files(source, root / "matching", Progress())
            self.assertEqual((root / "matching/punctuation/head.safetensors").read_bytes(), b"punctuation weights")
            self.assertFalse((root / "matching/provenance/punctuation-invalidation.json").exists())
            (source / "words.json").write_text('["<unk>", "hello", "чай"]')
            # Serving an incompatible original must still reject it.
            from speech_punctuation import Punctuator
            with self.assertRaisesRegex(ValueError, "punctuation vocabulary"):
                Punctuator(source / "punctuation", types.SimpleNamespace(root=source), None, "cpu")
            copy_model_files(source, root / "derived", Progress())
            self.assertFalse((root / "derived/punctuation").exists())
            self.assertEqual((root / "derived/reader.safetensors").read_bytes(), b"trained reader")
            self.assertEqual((source / "punctuation/head.safetensors").read_bytes(), b"punctuation weights")
            record = json.loads((root / "derived/provenance/punctuation-invalidation.json").read_text())
            self.assertTrue(record["requires_training"])
            self.assertEqual(record["source_vocabulary_sha256"], original)
            self.assertEqual(record["reader_vocabulary_sha256"], digest(source / "words.json"))
            self.assertEqual(record["source_head_sha256"], digest(source / "punctuation/head.safetensors"))

    def test_calibration_loads_and_exports_the_repaired_copy_without_changing_the_source(self):
        import torch
        from speech_calibration import run_job as calibrate
        from speech_dataset import digest
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); source = root / "source"; source.mkdir()
            (source / "words.json").write_text('["<unk>", "hello", "чай"]')
            (source / "reader.safetensors").write_bytes(b"trained reader")
            (source / "audio_encoder").mkdir()
            (source / "audio_encoder/model.safetensors").write_bytes(b"frozen encoder")
            (source / "asr-config.json").write_text('{"ctc_blank_logit_bias":0}')
            (source / "punctuation").mkdir()
            (source / "punctuation/config.json").write_text(json.dumps({"vocabulary_sha256":"a" * 64}))
            (source / "punctuation/head.safetensors").write_bytes(b"incompatible head")
            before = {str(p.relative_to(source)):digest(p) for p in source.rglob('*') if p.is_file()}
            manifest = root / "validation.jsonl"; manifest.write_text('{}\n')
            output = root / "output"; output.mkdir()
            def engine(artifact, device):
                self.assertEqual(artifact, output / "asr")
                self.assertFalse((artifact / "punctuation").exists())
                return types.SimpleNamespace(config={"ctc_blank_logit_bias":0}, device="cpu",
                    model=types.SimpleNamespace(encoder=object()),
                    vocabulary=types.SimpleNamespace(decode=lambda _:"hello"),
                    transcribe=lambda *args, **kwargs:{"text":"hello", "_ctc_scores":{
                        "blank":torch.tensor([0.]), "spoken":torch.tensor([1.]), "tokens":torch.tensor([1])}})
            progress = Progress()
            job = {"base_model_path":str(source), "dataset_source":str(manifest), "output_root":str(output),
                   "training_config":{"selection_subsets":["dev"], "blank_bias_candidates":[0]}}
            with (patch("asr_server.SpeechEngine", side_effect=engine),
                  patch("audio_ctc.load_manifest", return_value=[{"audio_path":"speech.wav", "text":"hello", "language":"en", "subset":"dev"}]),
                  patch("audio_ctc.read_audio", return_value=[.1]),
                  patch("model_artifact.model_quantization", return_value="none")):
                calibrate(job, progress)
            self.assertEqual(progress.reported["status"], "completed")
            self.assertEqual(progress.reported["evaluation"]["hard_wer"], 0)
            self.assertFalse((output / "asr/punctuation").exists())
            self.assertEqual((output / "asr/reader.safetensors").read_bytes(), b"trained reader")
            self.assertEqual(before, {str(p.relative_to(source)):digest(p) for p in source.rglob('*') if p.is_file()})

    def test_complete_candidate_is_reused_after_an_interrupted_comparison(self):
        from calibration_resume import identity, load
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); source = root / 'source'; source.mkdir()
            (source / 'reader.safetensors').write_bytes(b'exported')
            (source / 'audio_encoder').mkdir()
            (source / 'audio_encoder/model.safetensors').write_bytes(b'frozen')
            checkpoint = root / 'checkpoint.safetensors'; checkpoint.write_bytes(b'other')
            job = {'job_id':'comparison', 'assignment_id':1, 'base_model_path':str(source), 'output_root':str(root / 'first'),
                   'training_config':{'gpu_lease_id':'old-lease', 'training_image':'runtime@sha256:' + 'a'*64,
                       'calibration_checkpoints':[{'label':'step-100', 'step':100, 'job_id':'train', 'path':str(checkpoint)}]}}
            Path(job['output_root']).mkdir()
            calls = []
            def calibrate(local, progress):
                calls.append(Path(local['base_model_path']).name)
                if len(calls) == 2: raise RuntimeError('interrupted next candidate')
                target = Path(local['output_root']) / 'asr'
                copy_model_files(Path(local['base_model_path']), target, progress, True)
                progress.report('completed', complete=True, artifact_type='asr', artifact_path=str(target),
                                calibration={'eligible':True}, evaluation={'hard_wer':.2})
            def restore(local, progress):
                target = Path(local['output_root']) / 'asr'
                copy_model_files(source, target, progress, True)
                (target / 'reader.safetensors').write_bytes(b'other')
                progress.report('completed', artifact_path=str(target))
            module = types.ModuleType('speech_calibration'); module.run_job = calibrate
            with patch.dict(sys.modules, {'speech_calibration':module}), patch('speech_checkpoint.restore', restore):
                with self.assertRaisesRegex(RuntimeError, 'interrupted next'):
                    run_job(job, RuntimeProgress(job))
                second = {**job, 'output_root':str(root / 'second'), 'training_config':{
                    **job['training_config'], 'gpu_lease_id':'new-lease', 'calibration_resume_root':job['output_root']}}
                Path(second['output_root']).mkdir()
                resumed = RuntimeProgress(second)
                run_job(second, resumed)
            self.assertEqual(len(calls), 3)  # First candidate was not recalibrated.
            completed = json.loads((Path(second['output_root']) / 'training-report.json').read_text())
            self.assertEqual(completed['checkpoint_comparison']['count'], 2)
            key = identity(job)
            (root / 'first/candidates/0/calibrated/asr/reader.safetensors').write_bytes(b'tampered')
            with self.assertRaisesRegex(ValueError, 'changed|checksum'):
                load(job['output_root'], key, RuntimeProgress({'job_id':'verify', 'output_root':str(root / 'verification')}))

    def test_real_checkpoint_restore_preserves_progress_and_one_final_report(self):
        import torch
        from safetensors.torch import load_file, save_file

        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); source = root / 'source'; source.mkdir()
            (source / 'audio_encoder').mkdir()
            (source / 'audio_encoder/model.safetensors').write_bytes(b'frozen')
            save_file({'reader.weight':torch.tensor([1.0])}, source / 'reader.safetensors')
            (source / 'asr-config.json').write_text('{"ctc_blank_logit_bias": -0.5}')
            checkpoint = root / 'checkpoint-100/model.safetensors'
            checkpoint.parent.mkdir()
            save_file({'reader.weight':torch.tensor([2.0]), 'encoder.weight':torch.tensor([3.0])}, checkpoint)
            job = {'job_id':'comparison', 'assignment_id':7, 'base_model_path':str(source),
                   'output_root':str(root / 'output'), 'training_config':{'gpu_ids':['0'],
                   'gpu_budget_hours':1, 'calibration_checkpoints':[{'label':'step-100',
                   'path':str(checkpoint), 'step':100, 'job_id':'training',
                   'expected_sha256':hashlib.sha256(checkpoint.read_bytes()).hexdigest()}]}}
            progress = RuntimeProgress(job)

            def calibrate(local, candidate_progress):
                target = Path(local['output_root']) / 'asr'
                copy_model_files(Path(local['base_model_path']), target, candidate_progress, True)
                restored = load_file(target / 'reader.safetensors')['reader.weight'].item() == 2
                candidate_progress.report('completed', complete=True, artifact_type='asr',
                    artifact_path=str(target), evaluation={'hard_wer':.1 if restored else .2},
                    calibration={'eligible':True})
                self.assertFalse((progress.root / 'training-report.json').exists())

            module = types.ModuleType('speech_calibration'); module.run_job = calibrate
            with patch.dict(sys.modules, {'speech_calibration':module}):
                run_job(job, progress)

            report = json.loads((progress.root / 'training-report.json').read_text())
            self.assertEqual(report['checkpoint_comparison']['selected_step'], 100)
            self.assertEqual(load_file(progress.root / 'asr/reader.safetensors')['reader.weight'].item(), 2)
            metrics = [json.loads(line) for line in (progress.root / 'metrics.jsonl').read_text().splitlines()]
            self.assertTrue(any(row.get('candidate') == 'step-100' and row.get('verification_file') == 'model.safetensors' for row in metrics))
            self.assertEqual(len(Path(progress.config['gpu_budget_path']).read_text().splitlines()), 1)

    def test_candidate_file_verification_obeys_parent_stop(self):
        from speech_dataset import digest
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            job = {'job_id':'comparison', 'assignment_id':7, 'output_root':str(root), 'training_config':{}}
            progress = RuntimeProgress(job)
            (root / 'control.json').write_text('{"action":"stop","assignment_id":7}')
            source = root / 'model.safetensors'; source.write_bytes(b'weights')
            with self.assertRaisesRegex(InterruptedError, 'operator_stop'):
                digest(source, progress=CandidateProgress(progress, 'step-100'))
            self.assertEqual(progress.stop_reason, 'operator_stop')
            self.assertFalse((root / 'training-report.json').exists())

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
