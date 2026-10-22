"""Bind acoustic caches to checked encoder configuration and frontend content."""
import hashlib
import json
from pathlib import Path


def json_hash(value):
    return hashlib.sha256(json.dumps(value, sort_keys=True, separators=(",", ":"),
                                    allow_nan=False).encode()).hexdigest()


def encoder_configuration(document):
    from transformers import Gemma4AudioConfig
    value = json.loads(document)
    value = value.get("audio_config", value)
    if not isinstance(value, dict) or value.get("model_type") != "gemma4_audio":
        raise ValueError("select a supported audio encoder configuration")
    effective = Gemma4AudioConfig.from_dict(value).to_dict()
    for key in ["_name_or_path", "architectures", "transformers_version"]:
        effective.pop(key, None)
    return json_hash(effective)


def configuration_path(base):
    base = Path(base)
    nested = base / "audio_encoder" / "config.json"
    return nested if nested.is_file() else base / "config.json"


def configuration_proofs(documents):
    if not isinstance(documents, (list, tuple)) or len(documents) > 32:
        raise ValueError("select at most 32 encoder configuration proofs")
    proofs = {}
    for document in documents:
        if not isinstance(document, str) or len(document.encode()) > 65536:
            raise ValueError("encoder configuration proof must be a JSON document of at most 64 KiB")
        proofs[hashlib.sha256(document.encode()).hexdigest()] = encoder_configuration(document)
    return proofs


def frontend_identity(root):
    return json_hash(json.loads(Path(root).read_text()))


def cache_identity(root, metadata, proofs):
    if metadata.get("complete") is not True:
        raise ValueError("acoustic cache is incomplete")
    source = metadata["base_config_sha256"]
    canonical = metadata.get("encoder_config_sha256") or proofs.get(source)
    return {"encoder_sha256": metadata["encoder_sha256"],
            "base_config_sha256": canonical or source,
            "configuration_kind": "canonical" if canonical else "source",
            "audio_feature_layer": metadata["audio_feature_layer"],
            "frontend_sha256": frontend_identity(Path(root) / "vocabulary" / "preprocessor_config.json")}
