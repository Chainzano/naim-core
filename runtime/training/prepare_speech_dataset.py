"""Materialize public speech data as a node-local NAIM speech manifest."""
import argparse
import io
import json
from pathlib import Path


def main():
    import soundfile as sf
    from datasets import Audio, load_dataset
    from huggingface_hub import HfApi, snapshot_download
    parser = argparse.ArgumentParser()
    parser.add_argument("--output-root", required=True)
    parser.add_argument("--model-root", required=True)
    parser.add_argument("--model-id", default="google/embeddinggemma-2")
    args = parser.parse_args()
    root = Path(args.output_root).resolve()
    root.mkdir(parents=True, exist_ok=True)
    if (root / "train.jsonl").exists():
        raise ValueError("dataset output already exists; use a new output directory")
    info = HfApi().model_info(args.model_id)
    snapshot_download(args.model_id, revision=info.sha, local_dir=args.model_root,
                      allow_patterns=["*.json", "*.safetensors", "*.model", "tokenizer*", "1_Pooling/*", "LICENSE", "README.md"])
    evidence = {"model_id": args.model_id, "model_revision": info.sha, "dataset": "google/fleurs",
                "license": "CC-BY-4.0", "languages": ["ru", "en"], "splits": {}}
    for split, filename in [("train", "train"), ("validation", "validation"), ("test", "test")]:
        rows = []
        for language, config in [("ru", "ru_ru"), ("en", "en_us")]:
            data = load_dataset("google/fleurs", config, split=split).cast_column("audio", Audio(decode=False))
            seconds = 0
            for index, item in enumerate(data):
                encoded = item["audio"]
                audio, rate = sf.read(io.BytesIO(encoded["bytes"]) if encoded.get("bytes") else encoded["path"], dtype="float32")
                duration = len(audio) / rate
                if duration <= 0 or duration > 30:
                    continue
                relative = Path("audio") / language / split / f"{index:06d}.flac"
                target = root / relative
                target.parent.mkdir(parents=True, exist_ok=True)
                sf.write(target, audio, rate, format="FLAC")
                rows.append({"audio_path": str(relative), "text": item["transcription"], "language": language,
                             "split": split, "duration_seconds": duration, "sample_rate": rate, "source_id": item["id"]})
                seconds += duration
            evidence["splits"][f"{language}/{split}"] = {"rows": sum(row["language"] == language for row in rows), "seconds": seconds}
        (root / f"{filename}.jsonl").write_text("".join(json.dumps(row, ensure_ascii=False) + "\n" for row in rows), encoding="utf-8")
    (root / "sources.json").write_text(json.dumps(evidence, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(evidence, indent=2))


if __name__ == "__main__":
    main()
