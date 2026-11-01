"""Train-only KenLM artifacts and compact-token Flashlight integration."""
import json
from pathlib import Path
import subprocess


FORMAT = "kenlm-word-v2"


def checked_model(root, config):
    from artifact_transfer import safe_relative
    from executor_sdk import checksum
    root = Path(root).resolve()
    path = root / safe_relative(config["ctc_lm_path"])
    if not path.resolve().is_relative_to(root) or not path.is_file() or checksum(path) != config["ctc_lm_sha256"]:
        raise ValueError("the saved language model differs from its checked package")
    metadata = json.loads((path.parent / "language-model.json").read_text())
    if metadata.get("format") != FORMAT or metadata.get("model_file") != path.name:
        raise ValueError("connect a checked binary word language model")
    if metadata["model_sha256"] != config["ctc_lm_sha256"]:
        raise ValueError("language model identity differs from its checked package")
    if metadata["vocabulary_sha256"] != checksum(root / "words.json") or metadata["language"] != config["ctc_lm_language"]:
        raise ValueError("language model vocabulary or language differs from the checked package")
    return str(path.resolve())


def flashlight_model(model, words):
    """Map compact CTC IDs through the standard native KenLM implementation."""
    from flashlight.lib.text.decoder.kenlm import KenLM
    from flashlight.lib.text.dictionary import Dictionary
    dictionary = Dictionary()
    for index, word in enumerate(words):
        # Blank is never scored by the CTC decoder. Its dictionary slot must
        # still exist so that all nonblank compact IDs retain their values.
        dictionary.add_entry("" if word is None else word, index)
    return KenLM(model, dictionary)


def main():
    from executor_sdk import artifact, checksum, emit, request, result, stopped
    from executors.framework_support import checked_input
    from executors.speech_inputs import read_rows
    from progress import atomic_json
    from speech_text import normalize
    value = request()
    source, vocabulary = [checked_input(value, key) for key in ["dataset", "model"]]
    config = value["parameters"]
    root = Path(value["output_root"]) / "language-model"
    root.mkdir()
    words = Path(vocabulary["path"]) / "words.json"
    if not words.is_file():
        raise ValueError("word language models need a saved word-reader dictionary")
    count = 0
    with (root / "training.txt").open("w", encoding="utf-8") as writer:
        for row in read_rows(source, "train"):
            if stopped():
                raise InterruptedError("language model preparation stopped")
            if row["language"] == config["language"]:
                text = normalize(row["text"])
                if text:
                    writer.write(text + "\n")
                    count += 1
    if not count:
        raise ValueError("the selected language has no training text")
    emit("events", phase="building-language-model", training_rows=count, order=config["order"])
    with (root / "training.txt").open("rb") as source_text, (root / "model.arpa").open("wb") as output:
        subprocess.run(["lmplz", "-o", str(config["order"]), "--discount_fallback", "--memory", "512M",
                        "--temp_prefix", str(root / "temporary")], stdin=source_text, stdout=output, check=True)
    subprocess.run(["build_binary", str(root / "model.arpa"), str(root / "model.binary")], check=True)
    arpa_sha256 = checksum(root / "model.arpa")
    (root / "model.arpa").unlink()
    (root / "training.txt").unlink()
    atomic_json(root / "language-model.json", {"format": FORMAT, "language": config["language"],
        "model_file": "model.binary", "arpa_sha256": arpa_sha256,
        "order": config["order"], "split": "train", "training_rows": count, "dataset_id": source["sha256"],
        "vocabulary_sha256": checksum(words), "model_sha256": checksum(root / "model.binary")})
    result({"model": artifact("model", root, format=FORMAT, complete=True)})


if __name__ == "__main__":
    main()
