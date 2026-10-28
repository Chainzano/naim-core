"""Keep a reference reader's output distribution on selected training languages."""
import json
import math
import re
from pathlib import Path

import torch
from torch.nn import functional as F


def language_code(value):
    return str(value or "").strip().lower().replace("_", "-").split("-")[0]


def options(config):
    weight = config.get("reference_retention_weight", 0)
    temperature = config.get("reference_retention_temperature", 2)
    for key, value, low, high in [("weight", weight, 0, 10), ("temperature", temperature, .1, 20)]:
        if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value) or not low <= value <= high:
            raise ValueError("reference retention " + key + " is outside its allowed range")
    languages = config.get("reference_retention_languages", [])
    if (not isinstance(languages, list)
            or any(not isinstance(value, str) or not re.fullmatch(r"[a-z]{2,3}", value) or value == "mul" for value in languages)
            or len(languages) != len(set(languages))):
        raise ValueError("reference retention needs distinct explicit language codes")
    if weight and not languages:
        raise ValueError("select the languages whose reference behavior must be retained")
    return float(weight), float(temperature), set(languages)


def aligned_vocabulary(candidate, reference):
    if candidate.decoder != reference.decoder:
        raise ValueError("reference retention requires the same decoder vocabulary")
    if reference.decoder == "word_embeddings":
        if candidate.words[:len(reference.words)] != reference.words:
            raise ValueError("reference word IDs must be an unchanged prefix of the candidate dictionary")
    elif candidate.processor.serialized_model_proto() != reference.processor.serialized_model_proto():
        raise ValueError("reference retention requires the same subword tokenizer")


def distribution_loss(candidate, reference, lengths, temperature):
    """Reference classes map to the unchanged candidate prefix, including blank."""
    if (candidate.ndim != 3 or reference.ndim != 3 or candidate.shape[:2] != reference.shape[:2]
            or reference.shape[-1] > candidate.shape[-1] or lengths.shape != candidate.shape[:1]):
        raise ValueError("reference retention requires aligned frames and vocabulary IDs")
    if not torch.isfinite(lengths).all() or (lengths <= 0).any() or (lengths > candidate.shape[1]).any():
        raise ValueError("reference retention frame lengths are invalid")
    frames = torch.arange(candidate.shape[1], device=candidate.device)[None, :] < lengths[:, None]
    # Normalize across every candidate class. Extra classes must not absorb
    # reference probability mass, even when they are absent from the teacher.
    candidate = (candidate[frames].float() / temperature).log_softmax(-1)
    reference = (reference.detach()[frames].float() / temperature).log_softmax(-1)
    return F.kl_div(candidate[:, :reference.shape[-1]], reference, reduction="batchmean", log_target=True) * temperature ** 2


class RetentionDataset(torch.utils.data.Dataset):
    def __init__(self, dataset, rows, languages):
        if len(dataset) != len(rows):
            raise ValueError("reference retention rows differ from the training dataset")
        if languages - {language_code(row["language"]) for row in rows}:
            raise ValueError("a reference retention language has no training rows")
        self.dataset, self.rows, self.languages = dataset, rows, languages

    def __len__(self):
        return len(self.dataset)

    def __getitem__(self, index):
        return {**self.dataset[index], "reference_retention": language_code(self.rows[index]["language"]) in self.languages}


def retention_collator(collator):
    def collate(rows):
        return {**collator(rows), "reference_retention": torch.tensor(
            [row.get("reference_retention", False) for row in rows], dtype=torch.bool)}
    return collate


class ReferenceRetention:
    def __init__(self, path, model, vocabulary, config, device, *, cached=False):
        from audio_ctc import CTCReader, Vocabulary, initialize_reader, load_encoder
        from progress import frozen_parameter_hash
        self.weight, self.temperature, self.languages = options(config)
        if not path or not config.get("initial_reader_path") or not config.get("reference_retention_sha256"):
            raise ValueError("reference retention requires checked reference and initial reader identities")
        path = Path(path)
        reference_config = json.loads((path / "asr-config.json").read_text())
        reference_vocabulary = Vocabulary(path, reference_config["decoder"])
        aligned_vocabulary(vocabulary, reference_vocabulary)
        source_frontend = json.loads((path / "preprocessor_config.json").read_text())
        candidate_frontend = json.loads((Path(config["initial_reader_path"]) / "preprocessor_config.json").read_text())
        if source_frontend != candidate_frontend:
            raise ValueError("reference retention requires the same audio frontend")
        encoder = load_encoder(path)
        encoder.requires_grad_(False)
        if cached and (reference_config.get("audio_feature_layer", "projected") != config.get("audio_feature_layer", "projected")
                       or frozen_parameter_hash(encoder) != frozen_parameter_hash(model.encoder)):
            raise ValueError("reference encoder differs from cached features; use raw audio")
        self.model = CTCReader(encoder, reference_vocabulary, reference_config)
        initialize_reader(self.model, path / "reader.safetensors", reference_config)
        if vocabulary.decoder == "word_embeddings" and not torch.equal(
                model.prototypes[:len(reference_vocabulary.words)], self.model.prototypes):
            raise ValueError("reference word vectors differ from the candidate dictionary")
        self.model.requires_grad_(False).to(device).eval()
        self.summary = {"reference_sha256": config["reference_retention_sha256"], "weight": self.weight,
                        "temperature": self.temperature, "languages": sorted(self.languages)}

    def loss(self, inputs, outputs, selected):
        keys = {"input_features", "input_features_mask", "cached_features", "cached_mask"}
        selected = selected.to(outputs["logits"].device)
        batch = {key: value[selected] for key, value in inputs.items() if key in keys}
        with torch.no_grad(), torch.autocast("cuda", dtype=torch.bfloat16, enabled=outputs["logits"].is_cuda):
            reference = self.model(**batch)
        lengths = outputs["frame_lengths"][selected]
        if not torch.equal(lengths, reference["frame_lengths"]):
            raise ValueError("reference retention frame alignment changed")
        return self.weight * distribution_loss(outputs["logits"][selected], reference["logits"], lengths, self.temperature)
