"""Extend saved word IDs from training text without copying speech datasets."""
from collections import Counter
import json
from pathlib import Path

from speech_text import normalize

FORMAT = "speech-word-dictionary-v1"


def extend(previous, rows, maximum, progress=None):
    if (not isinstance(previous, list) or not previous or previous[0] != "<unk>"
            or any(not isinstance(word, str) or not word for word in previous)
            or len(previous) != len(set(previous))):
        raise ValueError("Connect a saved reader with unique words and an initial <unk> class.")
    if isinstance(maximum, bool) or not isinstance(maximum, int) or not 1 <= maximum <= 1000000:
        raise ValueError("Choose a maximum of 1 to 1000000 new words.")
    counts, total = Counter(), 0
    for index, row in enumerate(rows, 1):
        if progress and progress.should_stop():
            raise InterruptedError("word dictionary preparation stopped")
        counts.update(normalize(row["text"]).split())
        total = index
        if progress and index % 10000 == 0:
            progress.emit("metrics", phase="counting-training-words", rows_done=index)
    if not total or not counts:
        raise ValueError("Connect a nonempty training partition with spoken text.")
    known = set(previous)
    missing = sorted((word for word in counts if word not in known), key=lambda word: (-counts[word], word))
    additions = missing[:maximum]
    words = previous + additions
    summary = {"training_rows": total, "training_words": counts.total(), "original_classes": len(previous),
               "added_classes": len(additions), "output_classes": len(words),
               "oov_words_before": sum(counts[word] for word in missing),
               "oov_words_after": sum(counts[word] for word in missing[maximum:])}
    return words, summary


def prepare(value):
    from executor_sdk import artifact, checksum
    from executors.framework_support import FrameworkProgress, checked_input
    from executors.speech_inputs import read_rows
    from progress import atomic_json
    data = checked_input(value, "dataset", files=["train.jsonl"])
    model = checked_input(value, "model", files=["asr-config.json", "words.json"])
    source = Path(model["path"])
    if json.loads((source / "asr-config.json").read_text()).get("decoder") != "word_embeddings":
        raise ValueError("Connect a saved whole-word reader to extend its dictionary.")
    maximum = value["parameters"].get("max_new_words", 50000)
    words, summary = extend(json.loads((source / "words.json").read_text()), read_rows(data, "train"),
                            maximum, FrameworkProgress(value))
    root = Path(value["output_root"]) / "dictionary"
    root.mkdir()
    meta = {"format": FORMAT, "complete": True, "split": "train", "dataset_id": data["sha256"],
            "reader_id": model["sha256"], "source_words_sha256": checksum(source / "words.json"),
            "normalizer_sha256": checksum(Path(__file__).with_name("speech_text.py")),
            "max_new_words": maximum, "evaluation": summary}
    atomic_json(root / "words.json", words)
    atomic_json(root / "word-dictionary.json", meta)
    return artifact("dataset", root, format=FORMAT, dataset_id=data["sha256"], reader_id=model["sha256"]), {
        "kind": "report", "complete": True, "passed": True, "acceptance_eligible": False, **meta,
        "input_verification_scope": "Training text, saved word IDs and decoder settings only. No audio or model tensors were read."}


def bind(value, job):
    from executor_sdk import checksum
    from executors.framework_support import FrameworkProgress, checked_input
    from executors.speech_inputs import read_rows
    config = job["training_config"]
    if config.get("vocabulary_policy") != "extend" or config.get("decoder") != "word_embeddings":
        raise ValueError("Choose dictionary extension with a whole-word reader before connecting New word dictionary.")
    item = checked_input(value, "word_dictionary", files=["word-dictionary.json", "words.json"])
    root, model = Path(item["path"]), value["inputs"]["model"]
    meta = json.loads((root / "word-dictionary.json").read_text())
    source = Path(model["path"]) / "words.json"
    if (meta.get("format") != FORMAT or meta.get("complete") is not True or meta.get("split") != "train"
            or meta.get("dataset_id") != value["inputs"]["dataset"]["sha256"] or meta.get("reader_id") != model["sha256"]
            or meta.get("source_words_sha256") != checksum(source)
            or meta.get("normalizer_sha256") != checksum(Path(__file__).with_name("speech_text.py"))):
        raise ValueError("Prepare a new word dictionary for this exact reader, training dataset and text rules.")
    words, summary = extend(json.loads(source.read_text()), read_rows(value["inputs"]["dataset"], "train"),
                            meta.get("max_new_words"), FrameworkProgress(value))
    if json.loads((root / "words.json").read_text()) != words or meta.get("evaluation") != summary:
        raise ValueError("Rebuild the word dictionary from the connected training partition; keep existing word IDs.")
    config.update(word_vocabulary_source=str(root / "words.json"), word_dictionary_sha256=item["sha256"])


def main():
    from executor_sdk import request, result
    dictionary, report = prepare(request())
    result({"dictionary": dictionary, "report": report})


if __name__ == "__main__":
    main()
