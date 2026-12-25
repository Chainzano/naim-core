"""Checked text preparation and punctuation adaptation for Training graphs."""
from group_optimizer import rank_seed
from collections import Counter, defaultdict
import hashlib
import json
from pathlib import Path
import re
import shutil

import numpy as np

from progress import atomic_json
from speech_text import normalize

FORMAT = "speech-punctuation-v1"
DATA_FORMAT = "naim-punctuation-data-v1"


def partition_rows(rows):
    """Keep test data intact and exclude overlap from development and training."""
    selected = {name: [] for name in ["train", "validation", "test"]}
    excluded = Counter()
    texts, groups = set(), set()
    for split in ["test", "validation", "train"]:
        next_texts, next_groups = set(), set()
        for row in rows[split]:
            text, group = normalize(row["text_original"]), row["group_id"]
            if text in texts or group in groups:
                excluded[split + "_held_out_overlap"] += 1
                continue
            if split == "train" and text in next_texts:
                excluded["train_duplicate_text"] += 1
                continue
            selected[split].append(row)
            next_texts.add(text); next_groups.add(group)
        texts.update(next_texts); groups.update(next_groups)
    if any(not selected[name] for name in selected):
        raise ValueError("punctuation data requires nonempty disjoint train, validation and test splits")
    return selected, dict(excluded)


def prepare_data(parameters, root, progress):
    import pyarrow.parquet as pq
    from huggingface_hub import HfApi, HfFileSystem, hf_hub_download
    from speech_punctuation import labelled_words
    root = Path(root); root.mkdir(parents=True)
    rows = {name: [] for name in ["train", "validation", "test"]}
    exclusions, sources = Counter(), []
    fs = HfFileSystem()
    if len({source["name"] for source in parameters["sources"]}) != len(parameters["sources"]):
        raise ValueError("punctuation source names must be distinct")
    for source in parameters["sources"]:
        revision = source["revision"]
        if not re.fullmatch(r"[0-9a-f]{40}", revision):
            raise ValueError("pin each punctuation source to a full immutable revision")
        info = HfApi().dataset_info(source["repo_id"], revision=revision)
        if info.sha != revision:
            raise ValueError("punctuation source revision changed")
        license_dir = root / "licenses" / source["name"]; license_dir.mkdir(parents=True)
        card = hf_hub_download(source["repo_id"], "README.md", repo_type="dataset",
            revision=source.get("source_card_revision", revision), cache_dir=str(root.parent / "source-cache"))
        shutil.copyfile(card, license_dir / "README.md")
        files = []
        for part in source["partitions"]:
            matched = sorted(s.rfilename for s in info.siblings
                             if s.rfilename.startswith(part["prefix"]) and s.rfilename.endswith(".parquet"))
            if not matched:
                raise ValueError("no source Parquet files match " + part["prefix"])
            for filename in matched:
                progress.emit("events", phase="reading-punctuation-source", source=source["name"], file=filename)
                columns = list(dict.fromkeys([source["text_column"], *source.get("equals", {}),
                    *[source[k] for k in ["language_column", "group_column"] if source.get(k)]]))
                count = 0
                with fs.open(f"datasets/{source['repo_id']}@{revision}/{filename}", "rb", block_size=65536) as stream:
                    for batch in pq.ParquetFile(stream).iter_batches(batch_size=1000, columns=columns):
                        if progress.should_stop(): raise InterruptedError("punctuation preparation stopped")
                        for item in batch.to_pylist():
                            identity = source["name"] + ":" + filename + ":" + str(count); count += 1
                            language = item[source["language_column"]] if source.get("language_column") else source["language"]
                            if language not in parameters["languages"] or any(item.get(k) != v for k, v in source.get("equals", {}).items()):
                                exclusions[source["name"] + "_source_filter"] += 1; continue
                            text = item[source["text_column"]]
                            if not isinstance(text, str) or not normalize(text):
                                exclusions[source["name"] + "_empty"] += 1; continue
                            labelled = labelled_words(text)
                            if [r[0] for r in labelled] != normalize(text).split():
                                exclusions[source["name"] + "_token_alignment"] += 1; continue
                            if parameters.get("exclude_markup", True) and ("```" in text or "http://" in text or "https://" in text):
                                exclusions[source["name"] + "_markup"] += 1; continue
                            group = item.get(source.get("group_column")) if source.get("group_column") else identity
                            if group is None or not str(group).strip():
                                raise ValueError("source group identity is missing")
                            group = source["name"] + ":" + str(group)
                            split = part["split"]
                            if split == "train" and source.get("validation_fraction", 0):
                                fraction = int(hashlib.sha256(group.encode()).hexdigest()[:8], 16) / 2**32
                                if fraction < source["validation_fraction"]: split = "validation"
                            if split == "train" and not parameters.get("min_words", 3) <= len(labelled) <= parameters.get("max_words", 192):
                                exclusions[source["name"] + "_training_length"] += 1; continue
                            rows[split].append({"text_original": text, "language": language,
                                "group_id": group, "source": source["name"], "recording_id": identity})
                files.append({"path": filename, "rows_read": count})
        sources.append({**source, "files": files})
    rows, overlap = partition_rows(rows)
    exclusions.update(overlap)
    summary = {}
    for split, items in rows.items():
        with (root / (split + ".jsonl")).open("w") as out:
            for item in items: out.write(json.dumps(item, ensure_ascii=False) + "\n")
        counts = Counter(item["language"] for item in items)
        if set(counts) != set(parameters["languages"]):
            raise ValueError("every punctuation split must contain every selected language")
        summary[split] = {"rows": len(items), "languages": dict(counts), "question_rows": dict(Counter(
            item["language"] for item in items if "?" in item["text_original"]))}
    metadata = {"sources": sources, "splits": summary, "cross_split_matches": {}, "exclusions": dict(exclusions),
                "split_policy": "test first; exclude development overlap; exclude training overlap and duplicate text"}
    atomic_json(root / "data-quality.json", metadata)
    return metadata


def transfer_head(reader, reference, target, progress):
    """Retain head tensors only after checking all original IDs and vectors."""
    import torch
    from safetensors.torch import load_file
    from speech_dataset import digest
    reader, reference, target = Path(reader), Path(reference), Path(target)
    before = json.loads((reference / "words.json").read_text())
    after = json.loads((reader / "words.json").read_text())
    config = json.loads((reference / "punctuation/config.json").read_text())
    if config["vocabulary_sha256"] != digest(reference / "words.json", progress=progress):
        raise ValueError("source punctuation vocabulary binding is invalid")
    a = load_file(reference / "prototypes.safetensors")["prototypes"]
    b = load_file(reader / "prototypes.safetensors")["prototypes"]
    if (after[:len(before)] != before or a.dtype != b.dtype or a.shape[1:] != b.shape[1:]
            or a.shape[0] != len(before) or b.shape[0] != len(after) or not torch.equal(a, b[:len(before)])):
        raise ValueError("punctuation transfer requires unchanged source word IDs and fixed vectors")
    target.mkdir(parents=True)
    for name in ["words.json", "prototypes.safetensors"]:
        if progress.should_stop(): raise InterruptedError("punctuation transfer stopped")
        shutil.copyfile(reader / name, target / name)
    shutil.copyfile(reference / "punctuation/head.safetensors", target / "head.safetensors")
    config["vocabulary_sha256"] = digest(target / "words.json", progress=progress)
    atomic_json(target / "config.json", config)
    proof = {"source_vocabulary_sha256": digest(reference / "words.json"),
             "vocabulary_sha256": config["vocabulary_sha256"], "preserved_word_count": len(before),
             "word_count": len(after), "head_sha256": digest(target / "head.safetensors"),
             "source_vectors_sha256": digest(reference / "prototypes.safetensors", progress=progress),
             "vectors_sha256": digest(target / "prototypes.safetensors", progress=progress),
             "source_ids_and_vectors_unchanged": True}
    atomic_json(target / "transfer.json", proof)
    load_head(target, "cpu")
    return proof


def scores(punctuation, case):
    def measured(matrix, names):
        result = {}
        for i, name in enumerate(names):
            actual, predicted, correct = int(matrix[i].sum()), int(matrix[:, i].sum()), int(matrix[i, i])
            result[name] = {"support": actual, "predicted": predicted,
                "precision": correct / max(1, predicted), "recall": correct / max(1, actual),
                "f1": 2 * correct / max(1, actual + predicted)}
        return result
    punct = measured(punctuation, ["none", "comma", "period", "question"])
    casing = measured(case, ["lower", "title", "upper"])
    return {"punctuation": punct, "case": casing,
            "punctuation_macro_f1": sum(punct[k]["f1"] for k in ["comma", "period", "question"]) / 3,
            "case_macro_f1": sum(v["f1"] for v in casing.values()) / 3}


def attach_head(reader, component, target, progress):
    from speech_checkpoint import copy_model_files
    from speech_dataset import digest
    reader, component, target = Path(reader), Path(component), Path(target)
    for name in ["words.json", "prototypes.safetensors"]:
        if digest(reader / name, progress=progress) != digest(component / name, progress=progress):
            raise ValueError("punctuation component requires the reader's exact vocabulary and fixed vectors")
    load_head(component, "cpu")
    copy_model_files(reader, target, progress)
    (target / "punctuation").mkdir(exist_ok=True)
    for name in ["config.json", "head.safetensors"]:
        shutil.copyfile(component / name, target / "punctuation" / name)
    atomic_json(target / "provenance/punctuation-adaptation.json", {
        "head_sha256": digest(component / "head.safetensors"),
        "vocabulary_sha256": digest(component / "words.json"),
        "vectors_sha256": digest(component / "prototypes.safetensors"),
        "training": json.loads((component / "training.json").read_text()) if (component / "training.json").exists() else None})


def read_rows(root, split):
    with (Path(root) / (split + ".jsonl")).open() as stream:
        return [json.loads(line) for line in stream if line.strip()]


def load_head(root, device):
    from safetensors.torch import load_file
    from audio_ctc import Vocabulary
    from speech_punctuation import Punctuator
    root = Path(root)
    return Punctuator(root, Vocabulary(root, "word_embeddings"),
                      load_file(root / "prototypes.safetensors")["prototypes"], device)


def evaluate(root, data, split, device, progress):
    from speech_punctuation import labelled_words, PUNCTUATION
    head = load_head(root, device)
    groups = defaultdict(lambda: [np.zeros((4, 4), dtype=np.int64), np.zeros((3, 3), dtype=np.int64)])
    counts = defaultdict(Counter)
    rows = read_rows(data, split)
    if not rows: raise ValueError("punctuation evaluation split is empty")
    for i, row in enumerate(rows):
        if progress.should_stop(): raise InterruptedError("punctuation evaluation stopped")
        words = labelled_words(row["text_original"])
        predicted = head.predict([word for word, _, _ in words])
        if len(predicted) != len(words): raise ValueError("punctuation prediction length changed")
        for key in [row["language"], "source:" + row["source"] + ":" + row["language"]]:
            group = groups[key]
            counts[key]["rows"] += 1
            counts[key]["words"] += len(words)
            counts[key]["unknown_words"] += sum(word not in head.ids for word, _, _ in words)
            for (_, p, c), (pp, pc) in zip(words, predicted):
                group[0][p, pp] += 1; group[1][c, pc] += 1
        formatted = " ".join((word.upper() if c == 2 else word.capitalize() if c == 1 else word.lower()) + PUNCTUATION[p]
                             for (word, _, _), (p, c) in zip(words, predicted))
        if normalize(formatted) != normalize(row["text_original"]):
            raise ValueError("punctuation changed word content")
        if i % 100 == 0: progress.emit("metrics", phase="punctuation-evaluating", processed_rows=i + 1, total_rows=len(rows))
    measured = {language: {**scores(*values), **counts[language]} for language, values in groups.items() if not language.startswith("source:")}
    sources = {key.removeprefix("source:"): {**scores(*values), **counts[key]} for key, values in groups.items() if key.startswith("source:")}
    return {"complete": True, "rows": len(rows), "languages": measured, "sources": sources, "word_content_preserved": True,
            "balanced_macro_f1": sum((v["punctuation_macro_f1"] + v["case_macro_f1"]) / 2 for v in measured.values()) / len(measured)}


def train(source, data, target, config, progress):
    from safetensors.torch import save_file
    from transformers import Trainer, TrainingArguments, set_seed
    from speech_sampling import EpochWeightedSampler
    from speech_punctuation import TextDataset, collate
    from progress import trainer_callback
    source, target = Path(source), Path(target)
    set_seed(config.get("seed", 42))
    head = load_head(source, "cuda")
    model = head.model.train()
    training = TextDataset(read_rows(data, "train"), head.words)
    validation = TextDataset(read_rows(data, "validation"), head.words)
    if not len(training) or not len(validation): raise ValueError("punctuation train and development splits must be nonempty")
    groups = list(zip(training.sources, training.languages))
    frequencies = Counter(groups)
    weights = [1 / frequencies[group] * (config.get("question_weight", 2) if 3 in row["punct_labels"] else 1)
               for group, row in zip(groups, training.rows)]
    class BalancedTrainer(Trainer):
        def _get_train_sampler(self, train_dataset=None):
            return EpochWeightedSampler(weights, rank_seed(self.args.seed))
    def metrics(prediction):
        result = []
        validation_groups = list(zip(validation.sources, validation.languages))
        for group in sorted(set(validation_groups)):
            indices = [i for i, value in enumerate(validation_groups) if value == group]
            matrices = []
            for predicted, labels, classes in zip(prediction.predictions, prediction.label_ids, [4, 3]):
                gold, actual = np.asarray(labels)[indices], np.asarray(predicted)[indices]
                keep = gold != -100
                matrices.append(np.bincount((gold[keep] * classes + actual[keep]).astype(int), minlength=classes**2).reshape(classes, classes))
            measured = scores(*matrices)
            result.append((measured["punctuation_macro_f1"] + measured["case_macro_f1"]) / 2)
        return {"balanced_macro_f1": float(np.mean(result))}
    args = TrainingArguments(output_dir=str(target.parent / "checkpoints"),
        num_train_epochs=config.get("epochs", 8), max_steps=config.get("max_steps", 2000),
        learning_rate=config.get("learning_rate", .00003), per_device_train_batch_size=config.get("batch_size", 32),
        per_device_eval_batch_size=64, bf16=True, eval_strategy="steps", eval_steps=config.get("eval_steps", 100),
        save_steps=config.get("eval_steps", 100), save_total_limit=1, logging_steps=20,
        load_best_model_at_end=True, metric_for_best_model="balanced_macro_f1", greater_is_better=True,
        report_to=[], remove_unused_columns=False, label_names=["punct_labels", "case_labels"], seed=config.get("seed", 42))
    trainer = BalancedTrainer(model=model, args=args, train_dataset=training, eval_dataset=validation,
        data_collator=collate, compute_metrics=metrics, callbacks=[trainer_callback(progress)],
        preprocess_logits_for_metrics=lambda logits, labels: tuple(value.argmax(-1) for value in logits))
    trainer.train()
    if progress.should_stop():
        raise InterruptedError("punctuation training stopped before checked export")
    target.mkdir(parents=True)
    for name in ["words.json", "prototypes.safetensors", "config.json", "transfer.json"]:
        if (source / name).is_file(): shutil.copyfile(source / name, target / name)
    save_file({name: value.detach().cpu().contiguous() for name, value in model.state_dict().items()
               if name != "prototypes"}, str(target / "head.safetensors"))
    measured = {"step": trainer.state.global_step, "best_validation_balanced_macro_f1": trainer.state.best_metric,
                "training_windows": len(training), "validation_windows": len(validation),
                "selection_split": "validation", "selection_balance": "source_and_language",
                "languages": dict(Counter(training.languages)),
                "source_language_windows": {source + ":" + language: count for (source, language), count in frequencies.items()}}
    atomic_json(target / "training.json", measured)
    return measured
