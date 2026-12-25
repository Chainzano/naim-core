"""SpeechT5 updates with checked X-vector conditioning and a saved vocoder."""
from group_optimizer import rank_seed
import json
from pathlib import Path
import shutil

from executor_sdk import artifact, emit, request, result, stopped
from executors.framework_support import FrameworkProgress, checked_input, cuda, evaluation, model_output, records
from progress import atomic_json, trainer_callback


def speech_row(processor, text, waveform, speaker, mel_bins):
    batch = processor(text=text, audio_target=waveform, sampling_rate=16000,
                      return_attention_mask=False, return_tensors="np")
    tokens, labels = batch["input_ids"], batch["labels"]
    if (tokens.ndim != 2 or tokens.shape[0] != 1 or
            labels.ndim != 3 or labels.shape[0] != 1 or
            labels.shape[2] != mel_bins):
        raise ValueError("SpeechT5 must return one token sequence and one mel spectrogram")
    return {"input_ids": tokens[0].tolist(), "labels": labels[0],
            "speaker_embeddings": speaker}


def speaker_features(value):
    import torch
    from transformers import AutoFeatureExtractor, AutoModelForAudioXVector
    from audio_ctc import read_audio
    from artifact_transfer import safe_relative
    data = checked_input(value, "dataset"); source = checked_input(value, "model")
    extractor = AutoFeatureExtractor.from_pretrained(source["path"], local_files_only=True, trust_remote_code=False)
    encoder = AutoModelForAudioXVector.from_pretrained(source["path"], local_files_only=True, trust_remote_code=False).to("cuda:0").eval()
    target = Path(value["output_root"]) / "speaker-features"; target.mkdir()
    counts, width = {}, None
    for split in ["train", "validation", "test"]:
        count = 0
        with (target / (split + ".jsonl")).open("w", encoding="utf-8") as stream:
            for row in records(data, split):
                if stopped(): raise InterruptedError("speaker feature extraction stopped")
                audio = row["audio"]; relative = audio["path"] if isinstance(audio, dict) else audio
                waveform = read_audio(Path(data["path"]) / safe_relative(relative))
                if not len(waveform): raise ValueError("speaker feature extraction needs nonempty audio")
                inputs = extractor(waveform, sampling_rate=16000, return_tensors="pt").to("cuda:0")
                with torch.inference_mode():
                    vector = torch.nn.functional.normalize(encoder(**inputs).embeddings, dim=-1)[0]
                if not torch.isfinite(vector).all(): raise ValueError("speaker encoder produced nonfinite features")
                width = vector.numel()
                stream.write(json.dumps({"row": count, "embedding": vector.cpu().tolist()}, allow_nan=False) + "\n")
                count += 1
                emit("metrics", phase="speaker-features", split=split, processed_rows=count, total_rows=data.get("splits", {}).get(split))
        if not count: raise ValueError("speaker feature splits must be nonempty")
        counts[split] = count
    atomic_json(target / "features.json", {"dataset_id": data["sha256"], "encoder_id": source["sha256"], "splits": counts, "width": width})
    return artifact("cache", target, format="speaker-xvectors-v1", dataset_id=data["sha256"], splits=counts)


def main():
    import numpy as np
    import torch
    import soundfile as sf
    from torch.utils.data import Dataset
    from transformers import SpeechT5ForTextToSpeech, SpeechT5HifiGan, SpeechT5Processor, Trainer, TrainingArguments, set_seed
    from audio_ctc import read_audio
    from artifact_transfer import safe_relative
    value = request(); cuda(value)
    params = value["parameters"]; set_seed(params.get("seed", 42))
    if value["operation"] == "speaker_features":
        result({"features": speaker_features(value)})
        return
    source = checked_input(value, "model"); data = checked_input(value, "dataset")
    features = checked_input(value, "features")
    feature_meta = json.loads((Path(features["path"]) / "features.json").read_text())
    if feature_meta["dataset_id"] != data["sha256"]:
        raise ValueError("speaker features belong to a different dataset version")
    model = SpeechT5ForTextToSpeech.from_pretrained(source["path"], local_files_only=True).to("cuda:0")
    processor = SpeechT5Processor.from_pretrained(source["path"], local_files_only=True)
    if feature_meta["width"] != model.config.speaker_embedding_dim:
        raise ValueError("speaker feature width does not match the speech model")
    root = Path(value["output_root"])
    class SpeechRows(Dataset):
        def __init__(self, split):
            self.rows = list(records(data, split))
            self.vectors = [json.loads(line)["embedding"] for line in (Path(features["path"]) / (split + ".jsonl")).read_text().splitlines()]
            if not self.rows or len(self.rows) != len(self.vectors):
                raise ValueError("speaker features do not cover the complete speech split")
        def __len__(self): return len(self.rows)
        def __getitem__(self, index):
            row = self.rows[index]; audio = row["audio"]
            relative = audio["path"] if isinstance(audio, dict) else audio
            waveform = read_audio(Path(data["path"]) / safe_relative(relative))
            return speech_row(processor, row["text"], waveform, self.vectors[index], model.config.num_mel_bins)
    def collate(rows):
        batch = processor.pad(input_ids=[{"input_ids": row["input_ids"]} for row in rows],
                              labels=[{"input_values": row["labels"]} for row in rows], return_tensors="pt")
        batch["labels"] = batch["labels"].masked_fill(batch["decoder_attention_mask"].unsqueeze(-1).ne(1), -100)
        del batch["decoder_attention_mask"]
        length = max(len(row["labels"]) // model.config.reduction_factor * model.config.reduction_factor for row in rows)
        if not length: raise ValueError("speech targets are too short")
        batch["labels"] = batch["labels"][:, :length]
        batch["speaker_embeddings"] = torch.tensor([row["speaker_embeddings"] for row in rows], dtype=torch.float32)
        return batch
    arguments = {"output_dir": str(root / "checkpoints"), "per_device_train_batch_size": params["batch_size"],
                 "per_device_eval_batch_size": params["batch_size"], "report_to": [], "use_cpu": False,
                 "remove_unused_columns": False, "logging_steps": 1, "seed": params["seed"], "data_seed": rank_seed(params["seed"]),
                 # SpeechT5 derives optional stop labels inside its forward pass.
                 "label_names": ["labels"], "prediction_loss_only": True}
    if value["operation"] == "train":
        arguments.update(max_steps=params["max_steps"], learning_rate=params["learning_rate"], save_steps=params["checkpoint_steps"], save_total_limit=2)
    split = "validation" if value["operation"] == "train" else params["split"]
    checked = SpeechRows(split); progress = FrameworkProgress(value)
    from training_checkpoint import TrainerCheckpoint
    recovery = TrainerCheckpoint(value, "transformers-tts") if value["operation"] == "train" else None
    trainer = Trainer(model=model, args=TrainingArguments(**arguments), data_collator=collate,
                      train_dataset=SpeechRows("train") if value["operation"] == "train" else None,
                      eval_dataset=checked, callbacks=[trainer_callback(progress)] + ([recovery.callback()] if recovery else []))
    if value["operation"] == "train":
        vocoder = checked_input(value, "vocoder")
        trainer.train(resume_from_checkpoint=recovery.resume_path)
        checkpoint = recovery.output(trainer)
        target = root / "model"; target.mkdir()
        model.save_pretrained(target, safe_serialization=True); processor.save_pretrained(target)
        shutil.copytree(vocoder["path"], target / "vocoder")
        atomic_json(target / "training.json", {"parameters": params, "dataset_id": data["sha256"], "speaker_encoder_id": feature_meta["encoder_id"], "steps": trainer.state.global_step})
        outputs = {"model": model_output(value, target, "tts", "transformers-speecht5-v1", quantization="none")}
        if checkpoint: outputs["checkpoint"] = checkpoint
        result(outputs)
    else:
        measured = trainer.evaluate()
        if "eval_loss" not in measured:
            raise ValueError("The complete speech synthesis check did not return its measured evaluation loss")
        if progress.should_stop(): raise InterruptedError("speech synthesis evaluation stopped")
        vocoder = SpeechT5HifiGan.from_pretrained(Path(source["path"]) / "vocoder", local_files_only=True).to("cuda:0")
        first = checked[0]
        with torch.inference_mode():
            waveform = model.generate_speech(torch.tensor([first["input_ids"]], device="cuda:0"),
                speaker_embeddings=torch.tensor([first["speaker_embeddings"]], device="cuda:0"), vocoder=vocoder)
        pcm = waveform.detach().cpu().numpy()
        if not pcm.size or not np.isfinite(pcm).all(): raise ValueError("speech model did not generate valid audio")
        sf.write(root / "preview.wav", pcm, 16000)
        measured.update(rows=len(checked), generated_audio_seconds=len(pcm) / 16000, speaker_conditioning="reference_audio")
        result({"report": evaluation(value, source, data, split, measured, passed=True, load_verified=True),
                "preview": artifact("media", root / "preview.wav", format="wav", mime_type="audio/wav")})


if __name__ == "__main__":
    main()
