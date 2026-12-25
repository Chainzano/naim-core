"""Portable CTC training with a pretrained audio tower and two reader types."""
from group_optimizer import rank_seed
import hashlib
import itertools
import json
import math
import os
import re
import shutil
from collections import Counter
from pathlib import Path

import numpy as np
import torch
from torch import nn
from torch.nn import functional as F

from progress import Progress, ValidationStopped, atomic_json, trainer_callback, frozen_parameter_hash
from speech_text import normalize


def load_manifest(path, dataset_root=None, dataset_sources=None, allow_empty_audio=False, *, source_names=None, allow_empty=False, languages=None):
    import soundfile as sf
    path = Path(path).resolve()
    root = Path(dataset_root or path.parent).resolve()
    rows, seen = [], set()
    sources = {source["name"]: Path(source["dataset_root"]).resolve() for source in dataset_sources or []}
    with path.open(encoding="utf-8") as stream:
        for number, line in enumerate(stream, 1):
            if not line.strip():
                continue
            row = json.loads(line)
            if not isinstance(row, dict) or any(not isinstance(row.get(key), str) or not row[key].strip()
                                               for key in ["audio_path", "text", "language"]):
                raise ValueError(f"speech row {number} requires audio_path, text and language strings")
            if languages is not None and row["language"] not in languages:
                continue
            source_root = root
            if row.get("dataset_source_name"):
                if row["dataset_source_name"] not in sources:
                    raise ValueError("speech row refers to an unknown dataset source")
                source_root = sources[row["dataset_source_name"]]
            if source_names and row.get("dataset_source_name") not in source_names:
                continue
            audio = (source_root / row["audio_path"]).resolve()
            if not audio.is_relative_to(source_root):
                raise ValueError(f"audio path leaves dataset root at line {number}")
            info = sf.info(audio)
            text = normalize(row["text"])
            if not text or (info.frames == 0 and not allow_empty_audio) or info.samplerate <= 0:
                raise ValueError(f"empty audio or transcript at line {number}")
            identity = str(audio)
            if identity in seen:
                raise ValueError(f"duplicate audio at line {number}")
            seen.add(identity)
            rows.append({**row, "audio_path": str(audio), "text": text,
                         "duration_seconds": info.duration, "sample_rate": info.samplerate,
                         "audio_frames": info.frames})
    if not rows and not allow_empty:
        raise ValueError("speech dataset is empty")
    return rows


def read_audio(path, target_rate=16000):
    import soundfile as sf
    from scipy.signal import resample_poly
    from math import gcd
    audio, rate = sf.read(path, dtype="float32", always_2d=True)
    audio = audio.mean(axis=1)
    if rate != target_rate:
        common = gcd(rate, target_rate)
        audio = resample_poly(audio, target_rate // common, rate // common).astype(np.float32)
    if not np.isfinite(audio).all():
        raise ValueError("audio contains non-finite samples")
    return audio


def load_encoder(base, dtype=torch.bfloat16):
    from safetensors import safe_open
    from transformers import AutoConfig, Gemma4AudioModel
    base = Path(base)
    if (base / "audio_encoder" / "config.json").exists():
        return Gemma4AudioModel.from_pretrained(base / "audio_encoder", dtype=dtype)
    config = AutoConfig.from_pretrained(base)
    if getattr(config, "audio_config", None) is None:
        raise ValueError("base model has no supported audio encoder")
    encoder = Gemma4AudioModel(config.audio_config).to(dtype=dtype)
    weights = {}
    for shard in sorted(base.glob("*.safetensors")):
        with safe_open(shard, framework="pt", device="cpu") as source:
            for key in source.keys():
                prefix = "audio_tower."
                if key.startswith(prefix):
                    weights[key[len(prefix):]] = source.get_tensor(key)
    if not weights:
        raise ValueError("pretrained audio tower weights are missing")
    encoder.load_state_dict(weights, strict=True)
    return encoder


def encoder_source_config_sha256(base):
    base = Path(base)
    path = base / "audio_encoder" / "config.json" if (base / "audio_encoder" / "config.json").exists() else base / "config.json"
    return hashlib.sha256(path.read_bytes()).hexdigest()


class Vocabulary:
    def __init__(self, root, decoder):
        self.root, self.decoder = Path(root), decoder
        if decoder == "subword":
            import sentencepiece as spm
            self.processor = spm.SentencePieceProcessor(model_file=str(self.root / "tokens.model"))
            self.size = self.processor.vocab_size() + 1
        else:
            self.words = json.loads((self.root / "words.json").read_text(encoding="utf-8"))
            self.ids = {word: index + 1 for index, word in enumerate(self.words)}
            self.size = len(self.words) + 1

    def encode(self, text):
        text = normalize(text)
        if self.decoder == "subword":
            return [value + 1 for value in self.processor.encode(text)]
        return [self.ids.get(word, 1) for word in text.split()]

    def decode(self, ids):
        ids = [value for value, _ in itertools.groupby(map(int, ids)) if value > 0]
        if self.decoder == "subword":
            return self.processor.decode([value - 1 for value in ids])
        return " ".join(self.words[value - 1] for value in ids)


def build_vocabulary(base, rows, artifact, config, device, progress=None, existing_root=None):
    artifact.mkdir(parents=True, exist_ok=True)
    decoder = config.get("decoder", "subword")
    if decoder == "subword":
        import sentencepiece as spm
        texts = artifact / "training-text.txt"
        texts.write_text("\n".join(row["text"] for row in rows), encoding="utf-8")
        spm.SentencePieceTrainer.train(input=str(texts), model_prefix=str(artifact / "tokens"),
                                      vocab_size=int(config.get("vocab_size", 2048)), model_type="unigram",
                                      character_coverage=1.0, bos_id=-1, eos_id=-1,
                                      hard_vocab_limit=False, byte_fallback=True)
        texts.unlink()
    elif decoder == "word_embeddings":
        from safetensors.torch import save_file
        from transformers import AutoConfig, AutoModel, AutoTokenizer
        if config.get("word_vocabulary_source"):
            words = json.loads(Path(config["word_vocabulary_source"]).read_text())
            if not isinstance(words, list) or not words or words[0] != "<unk>" or len(set(words)) != len(words):
                raise ValueError("word vocabulary must contain unique words and start with <unk>")
        else:
            words = ["<unk>"] + [word for word, _ in Counter(
                word for row in rows for word in row["text"].split()).most_common(int(config.get("word_vocab_size", 50000)))]
        vectors, start = [], 0
        if existing_root:
            from safetensors.torch import load_file
            previous = json.loads((Path(existing_root) / "words.json").read_text())
            if words[:len(previous)] != previous:
                raise ValueError("extended vocabulary must preserve every existing word ID")
            preserved = load_file(str(Path(existing_root) / "prototypes.safetensors"))["prototypes"]
            if preserved.ndim != 2 or len(preserved) != len(previous):
                raise ValueError("saved vocabulary vectors do not match its words")
            vectors.append(preserved)
            start = len(previous)
        atomic_json(artifact / "words.json", words)
        model_config = AutoConfig.from_pretrained(base)
        model_config.audio_config = model_config.vision_config = None
        model = AutoModel.from_pretrained(base, config=model_config, dtype=torch.bfloat16).to(device).eval()
        tokenizer = AutoTokenizer.from_pretrained(base)
        batch_size = int(config.get("prototype_batch_size", 256))
        with torch.inference_mode():
            for offset in range(start, len(words), batch_size):
                if progress and progress.should_stop():
                    raise InterruptedError("word-vector preparation stopped before completion")
                tokens = tokenizer(words[offset:offset + batch_size], padding=True, return_tensors="pt").to(device)
                features = model(**tokens).last_hidden_state.float()
                mask = tokens.attention_mask[..., None].float()
                vectors.append(F.normalize((features * mask).sum(1) / mask.sum(1).clamp_min(1), dim=-1).cpu())
        temporary = artifact / "prototypes.safetensors.partial"
        save_file({"prototypes": torch.cat(vectors).to(torch.bfloat16).contiguous()}, str(temporary))
        temporary.replace(artifact / "prototypes.safetensors")
        del model
        if torch.cuda.is_available():
            torch.cuda.empty_cache()
    else:
        raise ValueError("decoder must be subword or word_embeddings")
    from speech_checkpoint import remove_incompatible_punctuation
    remove_incompatible_punctuation(artifact, progress)
    return Vocabulary(artifact, decoder)


class TemporalReader(nn.Module):
    """A contextual reader built from standard PyTorch sequence layers."""
    def __init__(self, input_size, config):
        super().__init__()
        width = int(config.get("reader_hidden_size", 768))
        self.input = nn.Sequential(nn.LayerNorm(input_size), nn.Linear(input_size, width))
        kernel = int(config.get("reader_position_kernel", 15))
        if kernel < 1 or kernel % 2 != 1:
            raise ValueError("reader position kernel must be a positive odd number")
        self.position = nn.Conv1d(width, width, kernel, padding=kernel // 2, groups=width)
        layer = nn.TransformerEncoderLayer(width, int(config.get("reader_attention_heads", 12)),
                dim_feedforward=int(config.get("reader_intermediate_size", width * 4)),
                dropout=float(config.get("reader_dropout", 0.1)), activation="gelu", batch_first=True, norm_first=True)
        self.layers = nn.TransformerEncoder(layer, int(config.get("reader_layers", 12)),
                                            norm=nn.LayerNorm(width), enable_nested_tensor=False)

    def forward(self, hidden, mask):
        hidden = self.input(hidden).masked_fill(~mask[..., None], 0)
        hidden = hidden + self.position(hidden.transpose(1, 2)).transpose(1, 2)
        return self.layers(hidden, src_key_padding_mask=~mask)


def audio_features(encoder, input_features, mask, pre_projection):
    if pre_projection:
        # Use the public hidden-state capture API; keep pretrained weights intact.
        encoder.config.tie_last_hidden_states = False
        result = encoder(input_features=input_features, attention_mask=mask,
                         output_hidden_states=[encoder.config.num_hidden_layers - 1], return_dict=True)
        hidden = result.hidden_states[-1]
        if hidden.shape[-1] != encoder.config.hidden_size:
            raise ValueError("audio layer capture did not return pre-projection features")
        return hidden, result.attention_mask
    result = encoder(input_features=input_features, attention_mask=mask, return_dict=True)
    return result.last_hidden_state, result.attention_mask


class CTCReader(nn.Module):
    def __init__(self, encoder, vocabulary, config):
        super().__init__()
        from speech_diagnostics import validate_options
        validate_options(config)
        from speech_feature_transfer import options as feature_options
        self.teacher_feature_weight, _, _ = feature_options(config)
        self.augmentation_config = config
        self.encoder = encoder
        self.decoder = vocabulary.decoder
        self.pre_projection = config.get("audio_feature_layer", "projected") == "last_audio_layer"
        width = int(config.get("reader_hidden_size", 512))
        feature_width = encoder.config.hidden_size if self.pre_projection else encoder.config.output_proj_dims
        self.contextual = int(config.get("reader_layers", 0)) > 0
        self.reader = TemporalReader(feature_width, config) if self.contextual else nn.Sequential(
            nn.LayerNorm(feature_width), nn.Linear(feature_width, width), nn.GELU())
        if self.decoder == "subword":
            self.head = nn.Linear(width, vocabulary.size)
        else:
            from safetensors.torch import load_file
            prototypes = load_file(str(vocabulary.root / "prototypes.safetensors"))["prototypes"]
            self.register_buffer("prototypes", prototypes)
            self.head = nn.Linear(width, prototypes.shape[-1])
            self.blank = nn.Linear(width, 1)
            self.log_scale = nn.Parameter(torch.tensor(3.0))
        self.loss = nn.CTCLoss(blank=0, zero_infinity=False)
        from speech_word_correction import build as build_correction, rank as correction_rank
        count = correction_rank(config, self.decoder)
        self.word_correction = build_correction(width, len(self.prototypes), count, config.get("seed", 42)) if count else None
        self.train_encoder = config.get("method") in {"ctc_lora", "ctc_partial_encoder"}

    def train(self, mode=True):
        super().train(mode)
        if not self.train_encoder:
            self.encoder.eval()
        elif self.augmentation_config.get("method") == "ctc_partial_encoder":
            self.encoder.eval()
            for layer in self.encoder.layers[-self.augmentation_config.get("trainable_encoder_layers", 2):]:
                layer.train(mode)
        return self

    def forward(self, input_features=None, input_features_mask=None, labels=None,
                cached_features=None, cached_mask=None, augmentation_ids=None, augmentation_step=0):
        if cached_features is None:
            features, mask = audio_features(self.encoder, input_features, input_features_mask, self.pre_projection)
        else:
            if self.train_encoder:
                raise ValueError("encoder training cannot use frozen cached features")
            features, mask = cached_features, cached_mask
        if self.training and self.augmentation_config.get("feature_time_mask_probability", 0):
            from speech_diagnostics import mask_features
            features = mask_features(features, mask, self.augmentation_config, augmentation_ids, augmentation_step)
        hidden = self.reader(features.float(), mask) if self.contextual else self.reader(features.float())
        if self.decoder == "subword":
            logits = self.head(hidden)
        else:
            projected = F.normalize(self.head(hidden), dim=-1)
            # Autocast handles matmul inputs; do not expand the fixed dictionary first.
            prototypes = self.prototypes if torch.is_autocast_enabled(projected.device.type) else self.prototypes.to(projected.dtype)
            scores = projected @ prototypes.T
            scores = scores * self.log_scale.exp().clamp(max=100)
            if self.word_correction is not None:
                reduced = self.word_correction[0](hidden)
                # Fuse the residual product and addition instead of allocating
                # a second full dictionary-sized intermediate score tensor.
                scores = torch.addmm(scores.reshape(-1, scores.shape[-1]),
                    reduced.reshape(-1, reduced.shape[-1]), self.word_correction[1].weight.T).reshape_as(scores)
            logits = torch.cat((self.blank(hidden), scores), -1)
        logits = logits.masked_fill(~mask[..., None], -10000)
        lengths = mask.sum(-1).long()
        result = {"logits": logits, "frame_lengths": lengths}
        if self.training and self.teacher_feature_weight:
            result["teacher_hidden"] = hidden
        if labels is not None:
            mask = labels >= 0
            target_lengths = mask.sum(-1)
            repeats = ((labels[:, 1:] == labels[:, :-1]) & mask[:, 1:]).sum(-1)
            if ((target_lengths + repeats) > lengths).any():
                raise ValueError("CTC transcript needs more frames than the audio provides")
            result["loss"] = self.loss(logits.float().log_softmax(-1).transpose(0, 1),
                                       labels.masked_select(mask), lengths, target_lengths)
            if not torch.isfinite(result["loss"]):
                raise ValueError("CTC loss is not finite")
        return result


class SpeechDataset(torch.utils.data.Dataset):
    def __init__(self, rows, vocabulary):
        self.rows, self.vocabulary = rows, vocabulary

    def __len__(self):
        return len(self.rows)

    def __getitem__(self, index):
        from speech_diagnostics import sample_id
        row = self.rows[index]
        return {"audio": read_audio(row["audio_path"]), "labels": self.vocabulary.encode(row["text"]),
                "sample_id": sample_id(row)}


def collator(extractor):
    def collate(rows):
        features = extractor([row["audio"] for row in rows], sampling_rate=16000,
                             padding=True, max_length=None, truncation=False, return_tensors="pt")
        labels = torch.full((len(rows), max(len(row["labels"]) for row in rows)), -100, dtype=torch.long)
        for index, row in enumerate(rows):
            labels[index, :len(row["labels"])] = torch.tensor(row["labels"])
        return {"input_features": features["input_features"],
                "input_features_mask": features["input_features_mask"], "labels": labels,
                "augmentation_ids": torch.tensor([row["sample_id"] for row in rows], dtype=torch.long)}
    return collate


def build_training_arguments(config, root, device, has_validation):
    """Validate the runtime configuration without loading or executing a model."""
    from transformers import TrainingArguments
    if "warmup_ratio" in config:
        raise ValueError("use warmup_steps for a warmup fraction or step count")
    # Post-calibration compares exported readers in its own graph action.
    # Recovery save frequency must not schedule an inline development check.
    has_validation = has_validation and config.get("checkpoint_selection") != "post_calibration"
    return TrainingArguments(output_dir=str(root), max_steps=int(config.get("max_steps", -1)),
        num_train_epochs=float(config.get("num_train_epochs", 10)),
        per_device_train_batch_size=int(config.get("per_device_train_batch_size", 2)),
        per_device_eval_batch_size=int(config.get("per_device_eval_batch_size", 2)),
        gradient_accumulation_steps=int(config.get("gradient_accumulation_steps", 4)),
        learning_rate=float(config.get("learning_rate", 0.001)), bf16=device.type == "cuda", use_cpu=device.type != "cuda",
        logging_steps=int(config.get("logging_steps", 10)), save_steps=int(config.get("save_steps", 100)),
        save_total_limit=int(config.get("save_total_limit", 2)),
        eval_strategy="steps" if has_validation else "no", eval_steps=int(config.get("save_steps", 100)),
        load_best_model_at_end=has_validation, metric_for_best_model=config.get("selection_metric", "wer"), greater_is_better=False,
        weight_decay=float(config.get("weight_decay", 0.01)),
        warmup_steps=float(config.get("warmup_steps", 0.03)),
        lr_scheduler_type=config.get("lr_scheduler_type", "linear"), lr_scheduler_kwargs=config.get("lr_scheduler_kwargs", {}),
        report_to=[], remove_unused_columns=False, ddp_find_unused_parameters=False,
        ddp_broadcast_buffers=False,
        seed=int(config.get("seed", 42)), data_seed=rank_seed(config.get("seed", 42)))


def initialize_selection(trainer, config, selection, constraints, progress, *, selection_path=None):
    if config.get("checkpoint_selection") == "post_calibration" and not config.get("selection_baseline_constraints"):
        # The connected reference and mandatory calibration provide retention scores.
        # A full cached-feature baseline cannot select the calibrated winner here.
        selection["baseline_evaluation"] = "deferred_to_calibration"
        progress.emit("events", phase="baseline-deferred", message="Quality limits will be checked during calibration")
    else:
        progress.emit("events", phase="evaluating-baseline")
        baseline = trainer.evaluate()
        selection["baseline_metrics"] = baseline
        objective = "eval_" + config.get("selection_metric", "wer").removeprefix("eval_")
        derived = config.get("selection_baseline_constraints", [])
        for name in [objective, *derived]:
            value = baseline.get(name)
            if type(value) not in (int, float) or not math.isfinite(value):
                raise ValueError("the original speech baseline has no finite metric: " + name)
        selection["objective_best"] = baseline[objective]
        for name in derived:
            constraints[name] = baseline[name]
    selection["constraints"] = constraints
    selection["selected_step"] = 0
    if trainer.is_world_process_zero():
        atomic_json(selection_path or progress.root / "model-selection.json", selection)


def initialize_reader(model, path, config):
    from safetensors.torch import load_file
    state = load_file(str(path))
    body_only = config.get("reader_initialization", "full") == "body"
    if body_only:
        if config.get("decoder") != "subword" or config.get("vocabulary_policy", "preserve") != "preserve":
            raise ValueError("reader-body initialization requires a new subword head")
        state = {name: value for name, value in state.items() if name.startswith("reader.")}
        if not state or set(state) != {name for name in model.state_dict() if name.startswith("reader.")}:
            raise ValueError("initial reader body is incomplete or incompatible")
    elif config.get("vocabulary_policy", "preserve") == "extend":
        previous = state.get("prototypes")
        if previous is None or not torch.equal(previous, model.prototypes[:len(previous)].cpu()):
            raise ValueError("vocabulary extension changed the saved word vectors")
        state["prototypes"] = model.prototypes.detach().cpu()
    from speech_word_correction import initialize_state
    allowed_missing = initialize_state(model, state, config) if not body_only else set()
    missing, unexpected = model.load_state_dict(state, strict=False)
    if unexpected or any(not name.startswith("encoder.") and name not in allowed_missing
                         and not (body_only and name.startswith("head.")) for name in missing):
        raise ValueError("initial CTC reader does not match the training configuration")


def train_reader(trainer, config, progress, on_interrupted_checkpoint=None, on_native_save=None):
    """Retain completed optimizer work when a stop interrupts validation."""
    try:
        trainer.train(resume_from_checkpoint=config.get("resume_from_checkpoint"))
    except ValidationStopped as error:
        if not progress.stop_reason or trainer.state.global_step == 0:
            raise
        # Save current weights and optimizer together before loading a selected model.
        trainer._save_checkpoint(trainer.model, trial=None)
        if on_interrupted_checkpoint is not None: on_interrupted_checkpoint(trainer.state.global_step)
        if on_native_save is not None: on_native_save(Path(trainer.args.output_dir) / ("checkpoint-" + str(trainer.state.global_step)))
        if trainer.state.best_model_checkpoint:
            trainer._load_best_model()
        trainer.is_in_train = False
        progress.emit("events", phase="validation-stopped", step=trainer.state.global_step,
                      message=str(error))
        return str(error)
    return ""


def evaluate_reader(trainer, progress, **options):
    """Keep a selected reader when final evaluation cannot finish in time."""
    try:
        return trainer.evaluate(**options), ""
    except ValidationStopped as error:
        if not progress.stop_reason or trainer.state.global_step == 0:
            raise
        # Training has finished and restored its selected weights already.
        progress.emit("events", phase="validation-stopped", step=trainer.state.global_step,
                      message=str(error))
        return {}, str(error)


def train(job, progress=None, recovery=None):
    from transformers import AutoFeatureExtractor, Trainer, set_seed
    from safetensors.torch import save_file
    import jiwer
    config = {**job.get("training_config", {}), "method": job["method"]}
    set_seed(int(config.get("seed", 42)))
    progress = progress or Progress(job)
    root, base = Path(job["output_root"]), Path(job["base_model_path"])
    artifact = root / "asr"
    local_rank = int(os.environ.get("LOCAL_RANK", "0"))
    if not torch.cuda.is_available():
        raise ValueError("speech model training requires a CUDA GPU; CPU fallback is disabled")
    device = torch.device(f"cuda:{local_rank}")
    dtype = torch.bfloat16
    if device.type == "cuda":
        torch.cuda.set_device(device)
    owns_group = int(os.environ.get("WORLD_SIZE", "1")) > 1 and not torch.distributed.is_initialized()
    if owns_group:
        torch.distributed.init_process_group("nccl" if device.type == "cuda" else "gloo")
    rows = load_manifest(job["dataset_source"], config.get("dataset_root"), config.get("dataset_sources"))
    validation_source = config.get("validation_source")
    validation_path = Path(validation_source or Path(job["dataset_source"]).with_name("validation.jsonl"))
    if validation_source and not validation_path.is_file():
        raise ValueError("validation manifest was not found")
    validation = load_manifest(validation_path, config.get("dataset_root"), config.get("dataset_sources")) if validation_path.exists() else []
    deferred_selection = config.get("checkpoint_selection", "strict") == "post_calibration"
    needs_baseline = bool(config.get("selection_baseline_constraints"))
    periodic_rows = validation if not deferred_selection or needs_baseline else []
    maximum = int(config.get("periodic_validation_max_rows", 0))
    if maximum and len(periodic_rows) > maximum:
        groups = {}
        for row in validation:
            groups.setdefault((row["language"], row.get("subset", "")), []).append(row)
        periodic_rows = []
        for key in sorted(groups):
            group = groups[key]
            count = min(len(group), max(1, maximum // len(groups)))
            periodic_rows.extend(group[index] for index in np.linspace(0, len(group) - 1, count, dtype=int))
    if {row["audio_path"] for row in rows} & {row["audio_path"] for row in validation}:
        raise ValueError("training and validation audio overlap")
    resume = config.get("resume_from_checkpoint")
    from speech_training_checkpoint import SELECTION, load_baseline, read_selection, recovery_callback, save_baseline
    selection_path = root / SELECTION
    strict_baseline = not deferred_selection and bool(periodic_rows)
    needs_baseline = needs_baseline or strict_baseline
    if needs_baseline and not periodic_rows:
        raise ValueError("speech baseline evaluation requires validation recordings")
    selection = {"policy": "post_calibration" if deferred_selection else "strict", "selected_step": 0}
    constraints = dict(config.get("selection_constraints", {}))
    if resume:
        selection = read_selection(root, config, strict_baseline=strict_baseline, needs_baseline=needs_baseline)
        selection.pop("training_stop_reason", None)
        constraints = selection["constraints"]
        trainer_state = json.loads((Path(resume) / "trainer_state.json").read_text(encoding="utf-8"))
        best_path = trainer_state.get("best_model_checkpoint")
        selected_step = selection["selected_step"]
        if (selected_step > trainer_state["global_step"]
                or (best_path and Path(best_path).name != "checkpoint-" + str(selected_step))
                or (selected_step > 0 and not best_path)):
            raise ValueError("speech selection differs from the native Trainer state")
    if progress.rank == 0 and not resume:
        initial_reader = config.get("initial_reader_path") or config.get("vocabulary_root")
        if initial_reader:
            body_only = config.get("reader_initialization", "full") == "body"
            def omitted(directory, names):
                return set(names) & {"reader.safetensors", "words.json", "prototypes.safetensors", "tokens.model", "tokens.vocab", "punctuation", "provenance", "adapter"} if body_only and Path(directory) == Path(initial_reader) else set()
            shutil.copytree(initial_reader, artifact, dirs_exist_ok=True, ignore=omitted)
            if body_only:
                if config.get("decoder") != "subword":
                    raise ValueError("reader-body initialization requires a new subword head")
                build_vocabulary(base, rows, artifact, config, device, progress)
            if config.get("vocabulary_policy", "preserve") == "extend":
                if config.get("decoder") != "word_embeddings":
                    raise ValueError("vocabulary extension requires the word-embedding reader")
                build_vocabulary(config.get("prototype_model_path", base), rows, artifact, config, device, progress,
                                 existing_root=initial_reader)
        else:
            build_vocabulary(base, rows, artifact, config, device, progress)
    if torch.distributed.is_initialized():
        torch.distributed.barrier()
    vocabulary = Vocabulary(artifact, config.get("decoder", "subword"))
    progress.emit("events", phase="loading-model")
    encoder = load_encoder(base, dtype)
    encoder.requires_grad_(False)
    if job["method"] == "ctc_partial_encoder":
        from speech_encoder_training import enable_upper_layers
        enable_upper_layers(encoder, config)
    if job["method"] == "ctc_lora":
        from peft import LoraConfig, get_peft_model
        targets = [name for name, module in encoder.named_modules()
                   if isinstance(module, nn.Linear) and re.fullmatch(r"layers\.\d+\.self_attn\.(q_proj|v_proj)\.linear", name)]
        if not targets:
            raise ValueError("audio attention LoRA targets were not found")
        encoder = get_peft_model(encoder, LoraConfig(r=int(config.get("lora_r", 16)),
                                                   lora_alpha=int(config.get("lora_alpha", 32)), target_modules=targets))
    model = CTCReader(encoder, vocabulary, config)
    if config.get("initial_reader_path"):
        initial = Path(config["initial_reader_path"]) if config.get("reader_initialization") == "body" else artifact
        initialize_reader(model, initial / "reader.safetensors", config)
    extractor = AutoFeatureExtractor.from_pretrained(base)

    evaluation_references = [row["text"] for row in periodic_rows]
    evaluation_rows = periodic_rows

    def metrics(prediction):
        hypotheses = [normalize(vocabulary.decode(ids)) for ids in prediction.predictions]
        references = evaluation_references
        if len(references) != len(hypotheses):
            raise ValueError("evaluation predictions do not match the original transcripts")
        measured = {"wer": jiwer.wer(references, hypotheses), "cer": jiwer.cer(references, hypotheses)}
        for key in ["source", "subset", "dataset_source_name"]:
            for value in sorted({row.get(key, "unknown") for row in evaluation_rows}):
                indices = [index for index, row in enumerate(evaluation_rows) if row.get(key, "unknown") == value]
                measured[value + "_wer"] = jiwer.wer([references[index] for index in indices],
                                                     [hypotheses[index] for index in indices])
        from speech_diagnostics import hard_wer
        score = hard_wer(measured, config.get("selection_subsets", []))
        if score is not None:
            measured["hard_wer"] = score
        return measured

    evaluations = {} if deferred_selection else {language: SpeechDataset([row for row in validation if row.get("language") == language], vocabulary)
                   for language in sorted({row.get("language", "unknown") for row in validation})}
    arguments = build_training_arguments(config, root, device, bool(validation))
    train_dataset = SpeechDataset(rows, vocabulary)
    source_training_rows = rows
    data_collator = collator(extractor)
    caches = config.get("feature_cache_paths") or config.get("feature_cache_path")
    from speech_alignment import filter_training_alignment, raw_frame_counter
    frame_count = None
    if caches:
        from acoustic_identity import configuration_path, encoder_configuration, frontend_identity
        from speech_cache import CachedSpeechDataset, cached_collator
        from speech_dataset import identity
        cache_options = {"source_config_documents": config.get("source_config_documents", [])}
        train_dataset = CachedSpeechDataset(caches, rows, vocabulary, progress, **cache_options)
        expected_config = (encoder_configuration(configuration_path(base).read_text())
                           if train_dataset.configuration_kind == "canonical" else encoder_source_config_sha256(base))
        if (train_dataset.encoder_sha256 != frozen_parameter_hash(model.encoder)
                or train_dataset.base_config_sha256 != expected_config
                or train_dataset.frontend_sha256 != frontend_identity(Path(base) / "preprocessor_config.json")
                or train_dataset.layer != config.get("audio_feature_layer", "projected")):
            raise ValueError("cached features do not match the selected encoder and audio layer")
        frame_count = lambda row: train_dataset.entries[identity(row)][1]["frames"]
        data_collator = cached_collator
        evaluations = {language: CachedSpeechDataset(caches,
                       [row for row in validation if row.get("language") == language], vocabulary, progress, **cache_options)
                       for language in evaluations}
    training_data_quality = filter_training_alignment(
        train_dataset, frame_count or raw_frame_counter(extractor, encoder), progress)
    rows = train_dataset.rows
    if progress.rank == 0:
        atomic_json(root / "training-data-quality.json", training_data_quality)
    if caches:
        periodic_validation = CachedSpeechDataset(caches, periodic_rows, vocabulary, progress, **cache_options) if periodic_rows else None
    else:
        periodic_validation = SpeechDataset(periodic_rows, vocabulary) if periodic_rows else None
    from speech_retention import ReferenceRetention, RetentionDataset, options, retention_collator
    retention = None
    retention_weight, _, _ = options(config)
    if retention_weight:
        retention = ReferenceRetention(config.get("reference_retention_path"), model, vocabulary, config, device, cached=bool(caches))
        train_dataset = RetentionDataset(train_dataset, rows, retention.languages)
        data_collator = retention_collator(data_collator)
    from speech_teacher import TeacherDataset, sequence_loss, teacher_collator, teacher_weight
    transferred = None
    transfer_weight = teacher_weight(config)
    if transfer_weight:
        train_dataset = transferred = TeacherDataset(train_dataset, rows, vocabulary,
            config.get("teacher_targets_path"), config["dataset_version"], training_rows=source_training_rows)
        data_collator = teacher_collator(data_collator)
    from speech_feature_transfer import options as feature_options, collator as feature_collator, similarity_loss
    feature_weight, feature_points, feature_languages = feature_options(config)
    transferred_features = None
    if feature_weight:
        from speech_teacher_features import TeacherFeaturesDataset
        transferred_features = TeacherFeaturesDataset(train_dataset, rows, config["teacher_feature_path"],
            config["dataset_version"], feature_languages, training_rows=source_training_rows, progress=progress)
        train_dataset = transferred_features
        data_collator = feature_collator(data_collator)
    from speech_sampling import EpochWeightedSampler, eligible, sampling_summary, sampling_weights
    sample_weights = sampling_weights(rows, config.get("sampling_sources", config.get("dataset_sources")), config)

    class SpeechTrainer(Trainer):
        def create_optimizer(self):
            if self.optimizer is None and job["method"] == "ctc_partial_encoder":
                from speech_encoder_training import optimizer_groups
                groups = optimizer_groups(self.model, set(self.get_decay_parameter_names(self.model)),
                    self.args.learning_rate, config.get("encoder_learning_rate", 1e-7), self.args.weight_decay)
                optimizer, options = self.get_optimizer_cls_and_kwargs(self.args, self.model)
                self.optimizer = optimizer(groups, **options)
            return super().create_optimizer()

        def _save_checkpoint(self, model, trial):
            from training_checkpoint import save_before_rotation
            def complete():
                if (deferred_selection and job["method"] == "ctc_head"
                        and (self.state.global_step % self.args.save_steps == 0
                             or self.control.should_training_stop)):
                    retain_candidate(self.state.global_step)
                if recovery:
                    recovery.mark(Path(self.args.output_dir) / ("checkpoint-" + str(self.state.global_step)),
                                  bool(getattr(self.args, "fp16", False)))
            native_save = super()._save_checkpoint
            save_before_rotation(self, lambda: native_save(model, trial), complete)

        def compute_loss(self, model, inputs, return_outputs=False, **kwargs):
            selected = inputs.pop("reference_retention", None)
            teacher_labels = inputs.pop("teacher_labels", None)
            teacher_features = inputs.pop("teacher_features", None)
            teacher_feature_lengths = inputs.pop("teacher_feature_lengths", None)
            teacher_feature_selected = inputs.pop("teacher_feature_selected", None)
            inputs["augmentation_step"] = self.state.global_step
            loss, outputs = super().compute_loss(model, inputs, return_outputs=True, **kwargs)
            if retention and model.training and selected is not None and selected.any():
                loss = loss + retention.loss(inputs, outputs, selected)
            if transfer_weight and model.training and teacher_labels is not None:
                extra, counts = sequence_loss(outputs, teacher_labels, return_counts=True)
                loss = loss + transfer_weight * extra
                for key, count in counts.items():
                    name = "rank_0_" + key + "_presentations"
                    transferred.summary[name] = transferred.summary.get(name, 0) + count
            if feature_weight and model.training and teacher_feature_selected is not None and teacher_feature_selected.any():
                extra = similarity_loss(outputs["teacher_hidden"], teacher_features, outputs["frame_lengths"],
                    teacher_feature_lengths, teacher_feature_selected, feature_points)
                loss = loss + feature_weight * extra
            return (loss, outputs) if return_outputs else loss

        def _get_train_sampler(self, train_dataset=None):
            if sample_weights is not None:
                return EpochWeightedSampler(sample_weights, rank_seed(arguments.seed))
            return super()._get_train_sampler(train_dataset)

        def _determine_best_metric(self, metrics, trial):
            measured = metrics
            metric = "eval_" + config.get("selection_metric", "wer").removeprefix("eval_")
            value = measured[metric]
            improved = value < selection.get("objective_best", float("inf")) - float(config.get("early_stopping_threshold", 0.001))
            selection["objective_best"] = value if improved else selection.get("objective_best", value)
            selection["checks_without_improvement"] = 0 if improved else selection.get("checks_without_improvement", 0) + 1
            allowed = eligible(measured, constraints)
            selected = False
            if deferred_selection or (allowed and value < selection["baseline_metrics"][metric]):
                selected = super()._determine_best_metric(measured, trial)
            if selected:
                selection.update(selected_step=self.state.global_step, selected_metrics=measured)
            selection.update(last_metrics=measured, last_feasible=allowed, constraints=constraints)
            patience = int(config.get("early_stopping_patience", 0))
            if patience and selection["checks_without_improvement"] >= patience:
                self.control.should_training_stop = True
                selection["training_stop_reason"] = "early_stopping"
            if self.is_world_process_zero():
                atomic_json(selection_path, selection)
                progress.emit("events", phase="checkpoint-selection", selected_step=selection.get("selected_step", 0),
                              feasible=allowed, checks_without_improvement=selection["checks_without_improvement"])
            return selected

    def retain_candidate(step):
        from reader_candidates import save_candidate
        entry = save_candidate(model, root, step, limit=int(config.get("max_reader_candidates", 31)))
        progress.emit("events", phase="reader-candidate-saved", **entry)

    if config.get("retain_initial_reader") and not resume and progress.rank == 0:
        # A new optimizer must still compare against the connected trained
        # weights when choosing its calibrated result.
        if not deferred_selection or job["method"] != "ctc_head":
            raise ValueError("retaining initial reader weights requires frozen-reader calibrated selection")
        retain_candidate(0)

    trainer = SpeechTrainer(model=model, args=arguments, train_dataset=train_dataset,
                      eval_dataset=periodic_validation, data_collator=data_collator,
                      compute_metrics=metrics,
                      preprocess_logits_for_metrics=lambda logits, labels: (logits[0] if isinstance(logits, tuple) else logits).argmax(-1),
                      callbacks=[trainer_callback(progress), recovery_callback(config.get("recovery_save_steps", 1000))])
    frozen_before = frozen_parameter_hash(model.encoder) if progress.rank == 0 else None
    if not resume:
        if strict_baseline and trainer.is_world_process_zero():
            selection["baseline_weights_sha256"] = save_baseline(model, root)
        if needs_baseline or deferred_selection:
            initialize_selection(trainer, config, selection, constraints, progress, selection_path=selection_path)
        elif trainer.is_world_process_zero():
            selection["constraints"] = constraints
            atomic_json(selection_path, selection)
    progress.emit("events", phase="training")
    stop_detail = train_reader(trainer, config, progress)
    training_stop_reason = progress.stop_reason or selection.get("training_stop_reason") or (
        "step_limit" if arguments.max_steps > 0 else "epoch_limit")
    training_checkpoint = recovery.output(trainer) if recovery and trainer.is_world_process_zero() else None
    restored_baseline = strict_baseline and not trainer.state.best_model_checkpoint
    if restored_baseline:
        load_baseline(model, root)
        selection.update(selected_step=0, selected_metrics=selection["baseline_metrics"],
                         selection_state="no_improvement")
    evaluation = {}
    if evaluations and not progress.stop_reason and not deferred_selection:
        progress.emit("events", phase="evaluating")
        for language, dataset in evaluations.items():
            evaluation_references = [row["text"] for row in dataset.rows]
            evaluation_rows = dataset.rows
            measured, detail = evaluate_reader(trainer, progress, eval_dataset=dataset,
                                              metric_key_prefix=f"eval_{language}")
            if detail:
                evaluation = {}
                stop_detail = detail
                break
            if vocabulary.decoder == "word_embeddings":
                words = [word for row in dataset.rows for word in row["text"].split()]
                measured[f"eval_{language}_oov_rate"] = sum(word not in vocabulary.ids for word in words) / max(1, len(words))
            evaluation.update(measured)
    if trainer.is_world_process_zero():
        progress.emit("events", phase="exporting")
        checkpoint = trainer.state.best_model_checkpoint
        if deferred_selection and not trainer.state.best_model_checkpoint:
            selection.update(selected_step=trainer.state.global_step, selected_metrics={},
                             selection_state="unmeasured_trained_state")
            saved = root / ("checkpoint-" + str(trainer.state.global_step))
            checkpoint = str(saved) if saved.is_dir() else None
        frozen_after = frozen_parameter_hash(model.encoder)
        if frozen_after != frozen_before:
            raise ValueError("frozen audio encoder parameters changed during training")
        state = {name: value.detach().cpu().contiguous() for name, value in model.state_dict().items()
                 if not name.startswith("encoder.")}
        save_file(state, str(artifact / "reader.safetensors"))
        trainable_count = sum(value.numel() for value in model.parameters() if value.requires_grad)
        if job["method"] == "ctc_lora":
            model.encoder.save_pretrained(artifact / "adapter")
        exported_encoder = model.encoder.merge_and_unload() if job["method"] == "ctc_lora" else model.encoder
        exported_encoder.save_pretrained(artifact / "audio_encoder")
        extractor.save_pretrained(artifact)
        provenance = artifact / "provenance"
        provenance.mkdir(exist_ok=True)
        if training_data_quality is not None:
            atomic_json(provenance / "training-data-quality.json", training_data_quality)
        data_root = Path(config.get("dataset_root", Path(job["dataset_source"]).parent))
        for name in ["sources.json", "quality.json"]:
            if (data_root / name).is_file():
                shutil.copyfile(data_root / name, provenance / name)
        if (data_root / "licenses").is_dir():
            shutil.copytree(data_root / "licenses", artifact / "licenses", dirs_exist_ok=True)
        from speech_dataset import digest
        if selection:
            atomic_json(provenance / "model-selection.json", {**selection,
                "checkpoint": checkpoint, "training_stop_reason": training_stop_reason,
                "stop_reason": progress.stop_reason or training_stop_reason})
        atomic_json(provenance / "training.json", {"job_id": job["job_id"], "assignment_id": job.get("assignment_id"),
            "world_size": int(os.environ.get("WORLD_SIZE", "1")), "gpu_ids": config.get("gpu_ids", []),
            "encoder_sha256": frozen_after, "base_model_revision": config.get("base_model_revision"),
            "initial_reader_path": config.get("initial_reader_path"),
            "reader_initialization": config.get("reader_initialization", "full"),
            "initial_reader_sha256": digest(Path(config["initial_reader_path"]) / "reader.safetensors") if config.get("initial_reader_path") else None,
            "runtime_image": os.environ.get("NAIM_TRAINING_RUNTIME_IMAGE"),
            "dataset_version": config.get("dataset_version"),
            "word_dictionary_sha256": config.get("word_dictionary_sha256"),
            "source_sampling_weights": config.get("source_sampling_weights"),
            "word_sampling": sampling_summary(rows, sample_weights, config),
            "reference_retention": retention.summary if retention else None,
            "teacher_transfer": {**transferred.summary, "loss_weight": transfer_weight} if transferred else None,
            "teacher_feature_transfer": {**transferred_features.summary, "loss_weight": feature_weight,
                "temporal_points": feature_points, "selected_languages": sorted(feature_languages),
                "cache_sha256": config["teacher_feature_sha256"], "loss": "off_diagonal_temporal_cosine_gram_mse"}
                if transferred_features else None,
            "feature_augmentation": {key: value for key, value in config.items() if key.startswith("feature_time_mask_")},
            "selection_subsets": config.get("selection_subsets", []), "training_rows": len(rows),
            "training_hours": sum(row["duration_seconds"] for row in rows) / 3600})
        from model_artifact import model_quantization
        quantization = model_quantization(model.encoder)
        atomic_json(artifact / "asr-config.json", {"decoder": vocabulary.decoder, "method": job["method"],
                    "base_model_path": str(base), "reader_hidden_size": config.get("reader_hidden_size", 512),
                    **{key: config[key] for key in ["audio_feature_layer", "reader_layers", "reader_attention_heads",
                         "reader_intermediate_size", "reader_position_kernel", "reader_dropout", "ctc_blank_logit_bias", "word_correction_rank"] if key in config},
                    "encoder_quantization": quantization, "sample_rate": 16000, "languages": sorted({row["language"] for row in rows}),
                    "dataset_sha256": hashlib.sha256(Path(job["dataset_source"]).read_bytes()).hexdigest()})
        from reader_candidates import saved_candidates
        progress.report("stopped" if progress.stop_reason else "completed", artifact_type="asr",
                        artifact_path=str(artifact), model_size_bytes=sum(p.stat().st_size for p in artifact.rglob("*") if p.is_file()),
                        quantization=quantization, step=trainer.state.global_step, evaluation=evaluation, stop_detail=stop_detail,
                        requires_calibration=deferred_selection, training_stop_reason=training_stop_reason,
                        stop_reason=progress.stop_reason or training_stop_reason,
                        frozen_parameters_unchanged=True, frozen_parameter_sha256=frozen_after,
                        encoder_training_mode={"ctc_lora": "lora", "ctc_partial_encoder": "upper_layers"}.get(job["method"], "frozen"),
                        trainable_parameters=trainable_count, periodic_validation_rows=len(periodic_rows),
                        full_validation_rows=len(validation), best_validation_wer=trainer.state.best_metric,
                        model_selection={**selection, "checkpoint": checkpoint},
                        dataset_sources=config.get("dataset_sources", []),
                        training_data_quality=training_data_quality,
                        reader_candidates=saved_candidates(root), training_checkpoint=training_checkpoint)
    if owns_group:
        torch.distributed.destroy_process_group()
