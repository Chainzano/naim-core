"""Checked text targets from a local ASR teacher and sequence CTC transfer."""
from collections import Counter
import hashlib
import json
import math
from pathlib import Path
import re

from speech_text import normalize


FORMAT = "speech-teacher-targets-v1"


def teacher_weight(config):
    value = config.get("teacher_loss_weight", 0)
    if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value) or not 0 <= value <= 10:
        raise ValueError("teacher loss weight must be finite and between zero and ten")
    return float(value)


def load_targets(path, dataset_id, training_rows):
    """Share train-only identity checks between training and the CPU audit."""
    root = Path(path)
    meta = json.loads((root / "targets.json").read_text())
    if meta.get("format") != FORMAT or meta.get("dataset_id") != dataset_id or meta.get("split") != "train" or meta.get("complete") is not True:
        raise ValueError("connect complete teacher targets for this exact training dataset")
    targets = {}
    with (root / "targets.jsonl").open(encoding="utf-8") as stream:
        for line in stream:
            row = json.loads(line)
            key = row["pcm_sha256"]
            if not re.fullmatch(r"[a-f0-9]{64}", key) or key in targets or row["language"] not in meta["languages"]:
                raise ValueError("teacher targets need distinct checked PCM identities and selected languages")
            targets[key] = row
    if len(targets) != meta["rows"]:
        raise ValueError("teacher target count differs from its manifest")
    prepared = {row.get("pcm_sha256"): row for row in training_rows}
    if set(targets) - set(prepared):
        raise ValueError("teacher target audio is outside the training partition")
    for key, target in targets.items():
        row = prepared[key]
        if target["language"] != row["language"] or target.get("source_sha256") != row.get("sha256"):
            raise ValueError("teacher target source differs from its training recording")
    return meta, targets


def target_status(text, vocabulary):
    if not text:
        return "empty_target"
    if vocabulary.decoder == "word_embeddings" and any(word not in vocabulary.ids for word in text.split()):
        return "unknown_word"
    return "usable"


class TeacherDataset:
    def __init__(self, dataset, rows, vocabulary, path, dataset_id, *, training_rows=None):
        self.dataset = dataset
        meta, targets = load_targets(path, dataset_id, training_rows if training_rows is not None else rows)
        self.labels, reasons = [], Counter()
        for row in rows:
            target = targets.get(row.get("pcm_sha256"))
            labels = []
            if target is None:
                reasons["not_selected"] += 1
            elif target["language"] != row["language"] or target.get("source_sha256") != row.get("sha256"):
                raise ValueError("teacher target language differs from its training recording")
            else:
                text = normalize(target["text"])
                status = target_status(text, vocabulary)
                reasons[status] += 1
                if status == "usable":
                    labels = vocabulary.encode(text)
            self.labels.append(labels)
        if not reasons["usable"]:
            raise ValueError("the teacher has no usable training targets in this reader vocabulary")
        self.summary = {"teacher_model_id": meta["teacher_model_id"], "dataset_id": dataset_id,
                        "rows": len(rows), "targets": len(targets), "counts": dict(reasons)}

    def __len__(self):
        return len(self.dataset)

    def __getitem__(self, index):
        return {**self.dataset[index], "teacher_labels": self.labels[index]}


def teacher_collator(collator):
    def collate(rows):
        import torch
        result = collator(rows)
        labels = torch.full((len(rows), max(1, max(len(row.get("teacher_labels", [])) for row in rows))), -100, dtype=torch.long)
        for index, row in enumerate(rows):
            values = row.get("teacher_labels", [])
            labels[index, :len(values)] = torch.tensor(values, dtype=torch.long)
        return {**result, "teacher_labels": labels}
    return collate


def sequence_loss(outputs, labels, *, return_counts=False):
    import torch
    mask = labels >= 0
    lengths = mask.sum(-1)
    repeats = ((labels[:, 1:] == labels[:, :-1]) & mask[:, 1:]).sum(-1)
    selected = (lengths > 0) & (lengths + repeats <= outputs["frame_lengths"])
    counts = {"used": int(selected.sum()), "unalignable": int(((lengths > 0) & ~selected).sum())} if return_counts else None
    if not selected.any():
        loss = outputs["logits"].new_zeros(())
        return (loss, counts) if return_counts else loss
    targets = labels[selected]
    loss = torch.nn.functional.ctc_loss(outputs["logits"][selected].float().log_softmax(-1).transpose(0, 1),
        targets[targets >= 0], outputs["frame_lengths"][selected], lengths[selected], blank=0, zero_infinity=False)
    if not torch.isfinite(loss):
        raise ValueError("teacher CTC loss is not finite")
    return (loss, counts) if return_counts else loss


def load_gigaam(source, parameters, device):
    """Load the checked local teacher for text or acoustic features."""
    import gigaam
    root = Path(source["path"])
    name = parameters.get("teacher_model_name", "v3_rnnt")
    if not re.fullmatch(r"v[123]_(ctc|rnnt)", name) or not (root / (name + ".ckpt")).is_file():
        raise ValueError("connect the checked local GigaAM checkpoint for the selected model name")
    if name == "v1_rnnt" and not (root / (name + "_tokenizer.model")).is_file():
        raise ValueError("connect the local GigaAM tokenizer required by this checkpoint")
    return gigaam.load_model(name, device=device, download_root=str(root), use_flash=False)


def transcriber(source, parameters, device):
    """Use installed upstream code; source acquisition belongs to NAIM."""
    root = Path(source["path"])
    if parameters["teacher_backend"] == "gigaam":
        model = load_gigaam(source, parameters, device)
        def transcribe(audio, language):
            import torch
            if language not in {"ru", "auto"}:
                raise ValueError("this GigaAM teacher accepts Russian audio only")
            wave = torch.as_tensor(audio, device=device).unsqueeze(0)
            length = torch.tensor([len(audio)], device=device)
            with torch.inference_mode():
                encoded, encoded_length = model(wave, length)
                text, _ = model._decode(encoded, encoded_length, length, False)[0]
            return {"text": text}
        return transcribe
    if parameters["teacher_backend"] != "whisper":
        raise ValueError("select a supported installed teacher framework")
    from transformers import AutoProcessor, WhisperForConditionalGeneration
    import torch
    processor = AutoProcessor.from_pretrained(root, local_files_only=True)
    model = WhisperForConditionalGeneration.from_pretrained(root, local_files_only=True, dtype=torch.bfloat16).to(device).eval()
    def transcribe(audio, language):
        inputs = processor(audio, sampling_rate=16000, return_tensors="pt", return_attention_mask=True,
                           truncation=False, padding="longest")
        with torch.inference_mode():
            ids = model.generate(input_features=inputs.input_features.to(device, torch.bfloat16),
                                 attention_mask=inputs.attention_mask.to(device), language=language, task="transcribe",
                                 max_new_tokens=256, return_timestamps=parameters.get("return_timestamps",
                                     inputs.input_features.shape[-1] > model.config.max_source_positions * 2))
        return {"text": processor.batch_decode(ids, skip_special_tokens=True)[0]}
    return transcribe


def main():
    from executor_sdk import artifact, request, result
    from executors.framework_support import FrameworkProgress, checked_input, cuda, evaluation
    from executors.speech import native_job
    from audio_ctc import load_manifest, read_audio
    from benchmark_asr import measure
    from progress import atomic_json
    value = request()
    source, data = [checked_input(value, key) for key in ["model", "dataset"]]
    parameters = value["parameters"]
    split = parameters["split"]
    job = native_job(value, data, source)
    rows = load_manifest(Path(job["dataset_source"]).with_name(split + ".jsonl"),
                         job["training_config"]["dataset_root"], job["training_config"]["dataset_sources"])
    rows = [row for row in rows if row["language"] in parameters["languages"]]
    if not rows:
        raise ValueError("selected teacher languages have no records")
    progress = FrameworkProgress(value)
    transcribe = transcriber(source, parameters, cuda(value))
    target = Path(value["output_root"]) / "teacher"
    target.mkdir()
    if split == "validation":
        measured = measure(rows, transcribe, progress)
        if not measured["complete"]:
            raise InterruptedError("teacher evaluation stopped before full coverage")
        atomic_json(target / "evaluation.json", measured)
        measured.pop("records")
        result({"report": evaluation(value, source, data, split, measured, passed=True, load_verified=True)})
        return
    count, seen = 0, set()
    with (target / "targets.jsonl").open("w", encoding="utf-8") as writer:
        for row in rows:
            if progress.should_stop():
                raise InterruptedError("teacher targets stopped before complete publication")
            audio = read_audio(row["audio_path"])
            pcm = row.get("pcm_sha256", "")
            if not re.fullmatch(r"[a-f0-9]{64}", pcm) or not re.fullmatch(r"[a-f0-9]{64}", row.get("sha256", "")):
                raise ValueError("teacher source needs checked PCM and file identities")
            if pcm in seen:
                raise ValueError("teacher source contains repeated PCM")
            seen.add(pcm)
            text = normalize(transcribe(audio, row["language"])["text"])
            writer.write(json.dumps({"pcm_sha256": pcm, "source_sha256": row["sha256"],
                "decoded_pcm_sha256": hashlib.sha256(audio.tobytes()).hexdigest(),
                "language": row["language"], "text": text}, ensure_ascii=False) + "\n")
            count += 1
            if count % 10 == 0 or count == len(rows):
                progress.emit("metrics", phase="teacher-targets", rows_done=count, total_rows=len(rows))
    atomic_json(target / "targets.json", {"format": FORMAT, "dataset_id": data["sha256"],
        "teacher_model_id": source["sha256"], "split": "train", "languages": parameters["languages"], "rows": count, "complete": True})
    result({"targets": artifact("dataset", target, format=FORMAT, complete=True, dataset_id=data["sha256"]),
            "report": {"kind": "report", "complete": True, "passed": True, "evaluation": {"rows": count},
                       "dataset_manifest_sha256": data["sha256"], "candidate_id": source["sha256"], "split": "train"}})


if __name__ == "__main__":
    main()
