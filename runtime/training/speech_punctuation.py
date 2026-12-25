"""Train punctuation and case on fixed word vectors, without rewriting words."""
import hashlib
import json
import os
import re
import shutil
import unicodedata
from pathlib import Path

import numpy as np
import torch
from torch import nn
from torch.nn import functional as F
from safetensors.torch import load_file, save_file

from progress import atomic_json, trainer_callback
from speech_text import normalize

PUNCTUATION = ["", ",", ".", "?"]


def labelled_words(text):
    text = unicodedata.normalize("NFKC", text).replace("’", "'")
    matches = list(re.finditer(r"\w+(?:'\w+)*", text))
    result = []
    for index, match in enumerate(matches):
        word = match.group()
        tail = text[match.end():matches[index + 1].start() if index + 1 < len(matches) else len(text)]
        punct = 3 if "?" in tail else 2 if any(ch in tail for ch in ".!") else 1 if "," in tail else 0
        case = 2 if len(word) > 1 and word.isupper() else 1 if word[0].isupper() else 0
        result.append((normalize(word), punct, case))
    return result


class PunctuationHead(nn.Module):
    def __init__(self, prototypes, config):
        super().__init__()
        width = int(config.get("hidden_size", 256))
        self.register_buffer("prototypes", prototypes)
        self.input = nn.Linear(prototypes.shape[-1], width)
        self.position = nn.Embedding(int(config.get("window_words", 96)), width)
        layer = nn.TransformerEncoderLayer(width, 4, width * 4, dropout=0.1, activation="gelu",
                                            batch_first=True, norm_first=True)
        self.context = nn.TransformerEncoder(layer, 4, norm=nn.LayerNorm(width), enable_nested_tensor=False)
        self.punctuation = nn.Linear(width, len(PUNCTUATION))
        self.case = nn.Linear(width, 3)

    def forward(self, word_ids, attention_mask, punct_labels=None, case_labels=None):
        hidden = self.input(self.prototypes[word_ids].float())
        hidden = hidden + self.position(torch.arange(hidden.shape[1], device=hidden.device))[None]
        hidden = self.context(hidden, src_key_padding_mask=~attention_mask)
        punct, case = self.punctuation(hidden), self.case(hidden)
        result = {"punct_logits": punct, "case_logits": case}
        if punct_labels is not None:
            result["loss"] = F.cross_entropy(punct.flatten(0, 1).float(), punct_labels.flatten(), ignore_index=-100) + F.cross_entropy(
                case.flatten(0, 1).float(), case_labels.flatten(), ignore_index=-100)
        return result


class TextDataset(torch.utils.data.Dataset):
    def __init__(self, rows, words, window=96):
        ids = {word: index for index, word in enumerate(words)}
        self.rows = []
        self.languages = []
        self.sources = []
        for row in rows:
            labelled = labelled_words(row["text_original"])
            for offset in range(0, len(labelled), window):
                batch = labelled[offset:offset + window]
                if batch:
                    self.languages.append(row.get("language", "unknown"))
                    self.sources.append(row.get("source", "source"))
                    self.rows.append({"word_ids": [ids.get(word, 0) for word, _, _ in batch],
                                      "punct_labels": [punct for _, punct, _ in batch],
                                      "case_labels": [case for _, _, case in batch]})

    def __len__(self):
        return len(self.rows)

    def __getitem__(self, index):
        return self.rows[index]


def collate(rows):
    width = max(len(row["word_ids"]) for row in rows)
    result = {key: torch.full((len(rows), width), 0 if key == "word_ids" else -100, dtype=torch.long)
              for key in ["word_ids", "punct_labels", "case_labels"]}
    result["attention_mask"] = torch.zeros(len(rows), width, dtype=torch.bool)
    for index, row in enumerate(rows):
        count = len(row["word_ids"])
        for key in row:
            result[key][index, :count] = torch.tensor(row[key])
        result["attention_mask"][index, :count] = True
    return result


def train(job, progress):
    from group_optimizer import rank_seed
    from transformers import Trainer, TrainingArguments, set_seed
    if not torch.cuda.is_available():
        raise ValueError("punctuation training requires CUDA; CPU fallback is disabled")
    config = job["training_config"]
    set_seed(int(config.get("seed", 42)))
    vocabulary = Path(config["vocabulary_root"])
    words = json.loads((vocabulary / "words.json").read_text())
    prototypes = load_file(str(vocabulary / "prototypes.safetensors"))["prototypes"]
    source = config.get("punctuation_source", job["dataset_source"])
    rows = [json.loads(line) for line in Path(source).read_text().splitlines() if line.strip()]
    def development(row):
        return int(hashlib.sha256(str(row["speaker_id"]).encode()).hexdigest()[:8], 16) % 10 == 0
    validation = TextDataset([row for row in rows if development(row)], words)
    training = TextDataset([row for row in rows if not development(row)], words)
    if not len(training) or not len(validation):
        raise ValueError("punctuation requires disjoint nonempty training and development speaker groups")
    model = PunctuationHead(prototypes, {})
    def metrics(prediction):
        result = {}
        for name, predicted, labels in zip(["punctuation", "case"], prediction.predictions, prediction.label_ids):
            valid = labels != -100
            predicted, labels = np.asarray(predicted)[valid], np.asarray(labels)[valid]
            scores = []
            for value in np.unique(labels):
                true_positive = ((predicted == value) & (labels == value)).sum()
                denominator = (predicted == value).sum() + (labels == value).sum()
                scores.append(2 * true_positive / max(1, denominator))
            result[name + "_macro_f1"] = float(np.mean(scores))
        return result
    arguments = TrainingArguments(output_dir=job["output_root"], num_train_epochs=float(config.get("num_train_epochs", 20)),
        max_steps=int(config.get("max_steps", -1)), learning_rate=float(config.get("learning_rate", 0.0003)),
        per_device_train_batch_size=int(config.get("per_device_train_batch_size", 64)), per_device_eval_batch_size=64,
        bf16=True, eval_strategy="steps", eval_steps=200, save_steps=200, save_total_limit=2,
        logging_steps=20, load_best_model_at_end=True, metric_for_best_model="punctuation_macro_f1",
        greater_is_better=True, report_to=[], remove_unused_columns=False,
        label_names=["punct_labels", "case_labels"], seed=int(config.get("seed", 42)),
        data_seed=rank_seed(config.get("seed", 42)))
    trainer = Trainer(model=model, args=arguments, train_dataset=training, eval_dataset=validation,
        data_collator=collate, compute_metrics=metrics, callbacks=[trainer_callback(progress)],
        preprocess_logits_for_metrics=lambda logits, labels: tuple(value.argmax(-1) for value in logits))
    trainer.train(resume_from_checkpoint=config.get("resume_from_checkpoint"))
    if trainer.is_world_process_zero():
        root = Path(job["output_root"])
        base = Path(job["base_model_path"])
        combined = (base / "asr-config.json").is_file()
        if combined:
            shutil.copytree(base, root / "asr", dirs_exist_ok=True)
        target = root / "asr" / "punctuation" if combined else root / "punctuation"
        target.mkdir(exist_ok=True)
        save_file({name: value.detach().cpu().contiguous() for name, value in model.state_dict().items()
                   if name != "prototypes"}, str(target / "head.safetensors"))
        atomic_json(target / "config.json", {"hidden_size": 256, "window_words": 96, "punctuation": PUNCTUATION,
                     "vocabulary_sha256": hashlib.sha256((vocabulary / "words.json").read_bytes()).hexdigest()})
        if combined:
            atomic_json(root / "asr" / "provenance" / "punctuation.json", {"job_id": job["job_id"],
                "best_validation_macro_f1": trainer.state.best_metric, "training_rows": len(training),
                "validation_rows": len(validation), "split_rule": "speaker SHA-256 modulo 10; zero is development"})
        progress.report("stopped" if progress.stop_reason else "completed", artifact_type="asr" if combined else "speech_punctuation",
                        artifact_path=str(root / "asr" if combined else target), best_metric=trainer.state.best_metric,
                        training_rows=len(training), validation_rows=len(validation))


class Punctuator:
    def __init__(self, root, vocabulary, prototypes, device):
        self.config = json.loads((Path(root) / "config.json").read_text())
        if hashlib.sha256((vocabulary.root / "words.json").read_bytes()).hexdigest() != self.config["vocabulary_sha256"]:
            raise ValueError("punctuation vocabulary does not match the speech reader")
        self.words, self.device = vocabulary.words, device
        self.ids = {word: index for index, word in enumerate(self.words)}
        self.model = PunctuationHead(prototypes, self.config).to(device).eval()
        missing, unexpected = self.model.load_state_dict(load_file(str(Path(root) / "head.safetensors")), strict=False)
        if missing != ["prototypes"] or unexpected:
            raise ValueError("punctuation package is incomplete")

    @torch.inference_mode()
    def predict(self, words):
        result = []
        window, context = int(self.config["window_words"]), 12
        core = window - 2 * context
        if core <= 0:
            raise ValueError("punctuation window must exceed its overlap")
        for start in range(0, len(words), core):
            end = min(start + core, len(words))
            left, right = max(0, start - context), min(len(words), end + context)
            ids = torch.tensor([[self.ids.get(normalize(word), 0) for word in words[left:right]]], device=self.device)
            with torch.autocast("cuda", dtype=torch.bfloat16, enabled=str(self.device).startswith("cuda")):
                output = self.model(ids, torch.ones_like(ids, dtype=torch.bool))
            punctuation = output["punct_logits"][0].argmax(-1).cpu().tolist()
            cases = output["case_logits"][0].argmax(-1).cpu().tolist()
            for index in range(start, end):
                result.append((punctuation[index - left], cases[index - left]))
        return result

    def __call__(self, text):
        result = []
        for word, (punctuation, case) in zip(text.split(), self.predict(text.split())):
            formatted = word.upper() if case == 2 else word.capitalize() if case == 1 else word.lower()
            result.append(formatted + PUNCTUATION[punctuation])
        formatted = " ".join(result)
        if normalize(formatted) != normalize(text):
            raise ValueError("punctuation changed word content")
        return formatted
