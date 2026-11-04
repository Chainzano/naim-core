"""Measure training teacher coverage without model inference or label changes."""
from collections import Counter, defaultdict
import json
from pathlib import Path
from types import SimpleNamespace

from speech_teacher import load_targets, target_status
from speech_text import normalize


def audit(rows, targets, vocabulary, progress=None):
    import jiwer
    if not rows or not targets:
        raise ValueError("teacher target audit requires training records and targets")
    groups = defaultdict(Counter)
    seen = set()
    for index, row in enumerate(rows):
        if progress and progress.should_stop():
            raise InterruptedError("teacher target audit stopped before full coverage")
        key = row.get("pcm_sha256")
        if key in seen:
            raise ValueError("training records contain repeated PCM identities")
        seen.add(key)
        source = row.get("dataset_source_name") or row.get("source") or "unspecified"
        counts = Counter(training_rows=1)
        target = targets.get(key)
        if target is None:
            counts["not_selected"] = 1
        else:
            reference, text = normalize(row["text"]), normalize(target["text"])
            if not reference:
                raise ValueError("teacher target audit requires nonempty human transcripts")
            measured = jiwer.process_words(reference, text)
            status = target_status(text, vocabulary)
            counts.update(targets=1, reference_words=len(reference.split()),
                          exact_agreement=int(reference == text),
                          usable_exact_agreement=int(status == "usable" and reference == text))
            counts[status] += 1
            counts.update({name: getattr(measured, name) for name in ["substitutions", "deletions", "insertions"]})
        for group in [("all", "all", "all"), ("language", row["language"], "all"), ("source", row["language"], source)]:
            groups[group].update(counts)
        if progress and (index % 1000 == 0 or index + 1 == len(rows)):
            progress.emit("metrics", phase="auditing-teacher-targets", rows_done=index + 1, total_rows=len(rows))
    if set(targets) - seen:
        raise ValueError("teacher targets are outside the training partition")
    summaries = []
    for (kind, language, source), counts in sorted(groups.items()):
        errors = sum(counts[name] for name in ["substitutions", "deletions", "insertions"])
        summaries.append({"group": kind, "language": language, "source": source, **dict(counts),
                          "teacher_wer_against_human_labels": errors / counts["reference_words"] if counts["reference_words"] else None})
    return {"kind": "report", "complete": True, "passed": True, "split": "train", "acceptance_eligible": False,
            "evaluation": {"rows": len(rows), "targets": len(targets), "groups": summaries,
                "interpretation": "Agreement and WER use human labels as reference. They do not prove which transcript matches the audio. No labels, filters or training weights changed."}}


def main():
    from executor_sdk import checksum, request, result
    from executors.framework_support import FrameworkProgress, checked_input
    from executors.speech_inputs import read_rows
    value = request()
    data = checked_input(value, "dataset", files=["train.jsonl"])
    source = checked_input(value, "teacher_targets", files=["targets.json", "targets.jsonl"])
    model = checked_input(value, "model", files=["asr-config.json"])
    rows = read_rows(data, "train")
    if not rows:
        raise ValueError("connect a nonempty training dataset")
    meta, targets = load_targets(source["path"], data["sha256"], rows)
    root = Path(model["path"])
    config = json.loads((root / "asr-config.json").read_text())
    vocabulary = SimpleNamespace(decoder=config["decoder"])
    if vocabulary.decoder == "word_embeddings":
        checked_input(value, "model", files=["words.json"])
        vocabulary.ids = set(json.loads((root / "words.json").read_text()))
    elif vocabulary.decoder != "subword":
        raise ValueError("connect a supported word or subword reader")
    report = audit(rows, targets, vocabulary, FrameworkProgress(value))
    report.update(dataset_manifest_sha256=data["sha256"], candidate_id=model["sha256"],
                  teacher_targets_id=source["sha256"], teacher_model_id=meta["teacher_model_id"],
                  normalizer_sha256=checksum(Path(__file__).with_name("speech_text.py")),
                  input_verification_scope="Used metadata files only. Source audio and model tensors were not read.")
    if vocabulary.decoder == "word_embeddings":
        report["vocabulary_sha256"] = checksum(root / "words.json")
    result({"report": report})


if __name__ == "__main__":
    main()
