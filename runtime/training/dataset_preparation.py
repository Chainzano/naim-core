"""Versioned record preparation with explicit split and field policies."""
import hashlib
import json
from pathlib import Path
import shutil

from executor_sdk import checksum, stopped


def encode_record(value, assets, source_root, file_value=False):
    if isinstance(value, dict):
        if isinstance(value.get("bytes"), bytes):
            suffix = Path(value.get("path") or "media.bin").suffix or ".bin"
            payload = value["bytes"]
            name = hashlib.sha256(payload).hexdigest() + suffix
            path = assets / name
            if not path.exists(): path.write_bytes(payload)
            return {"path": "assets/" + name}
        if value.get("path") and "bytes" in value:
            return encode_record(value["path"], assets, source_root, file_value=True)
        return {key: encode_record(item, assets, source_root) for key, item in value.items()}
    if isinstance(value, (bytes, bytearray)):
        name = hashlib.sha256(value).hexdigest() + ".bin"
        (assets / name).write_bytes(value)
        return {"path": "assets/" + name}
    if isinstance(value, (list, tuple)):
        return [encode_record(item, assets, source_root) for item in value]
    if file_value and value:
        original = (source_root / str(value)).resolve()
        if not original.is_relative_to(source_root) or not original.is_file():
            raise ValueError("media file is outside its source artifact or missing")
        name = checksum(original) + original.suffix
        target = assets / name
        if not target.exists(): shutil.copyfile(original, target)
        return {"path": "assets/" + name}
    if hasattr(value, "tolist"): return encode_record(value.tolist(), assets, source_root)
    if hasattr(value, "item"): return encode_record(value.item(), assets, source_root)
    if hasattr(value, "isoformat"): return value.isoformat()
    return value


def write_prepared(sources, params, target, source_root, progress=None):
    """Preserve held-out rows. Only train duplicates and overlaps are removed."""
    target = Path(target)
    target.mkdir()
    assets = target / "assets"
    assets.mkdir()
    mapping = params.get("field_mapping") or {column: column for column in sources["train"].column_names}
    group = params.get("group_column", "")
    order = params.get("time_column", "")
    if group and order: raise ValueError("select either grouped or chronological splitting")
    validation = float(params["validation_fraction"])
    test = float(params["test_fraction"])
    if validation + test >= 1: raise ValueError("leave a positive training fraction")
    media_columns = set(params.get("file_columns", []))
    dedup_columns = params.get("dedup_columns", [])
    counts = {split: 0 for split in ["train", "validation", "test"]}
    identities = {name: set() for name in counts}
    overlaps = {}

    def record_split(identity, split):
        for other, values in identities.items():
            if other != split and identity in values:
                pair = "/".join(sorted([other, split]))
                overlaps[pair] = overlaps.get(pair, 0) + 1
        identities[split].add(identity)

    held_out_groups = {}
    excluded = 0
    def prepared(row):
        missing = set(mapping.values()) - set(row)
        if missing: raise ValueError("select existing source columns: " + ", ".join(sorted(missing)))
        record = {key: encode_record(row[column], assets, source_root, column in media_columns) for key, column in mapping.items()}
        identity_fields = {key: record[key] for key in dedup_columns} if dedup_columns else record
        text = json.dumps(identity_fields, ensure_ascii=False, sort_keys=True, allow_nan=False)
        return record, hashlib.sha256(text.encode()).hexdigest()
    streams = {split: (target / f"{split}.jsonl").open("w", encoding="utf-8") for split in counts}
    try:
        if params.get("split_mode", "preserve") == "preserve":
            for split in ["validation", "test", "train"]:
                if split not in sources: raise ValueError("source split is missing: " + split + "; select its name or create new splits from training data")
                for row in sources[split]:
                    if stopped(): raise InterruptedError("dataset preparation stopped")
                    record, identity = prepared(row)
                    if group:
                        if group not in row: raise ValueError("select an existing group column")
                        group_id = json.dumps(row[group], sort_keys=True, default=str)
                        previous = held_out_groups.get(group_id)
                        if previous and previous != split:
                            raise ValueError("group overlap between source splits; select disjoint official splits or create grouped splits")
                        if split != "train": held_out_groups[group_id] = split
                    if split == "train" and params.get("deduplicate", True) and any(identity in values for values in identities.values()):
                        excluded += 1
                        continue
                    record_split(identity, split)
                    streams[split].write(json.dumps(record, ensure_ascii=False, allow_nan=False) + "\n")
                    counts[split] += 1
                    if progress and counts[split] % 1000 == 0: progress(split, counts[split])
        else:
            rows = sources["train"]
            if order:
                if order not in rows.column_names: raise ValueError("select an existing time column")
                rows = rows.sort(order)
            if group and group not in rows.column_names: raise ValueError("select an existing group column")
            for index, row in enumerate(rows):
                if stopped(): raise InterruptedError("dataset preparation stopped")
                record, identity = prepared(row)
                if params.get("deduplicate", True) and any(identity in values for values in identities.values()):
                    excluded += 1
                    continue
                split_identity = str(row[group]) if group else identity
                position = (index + .5) / len(rows) if order else int(hashlib.sha256((str(params["seed"]) + ":" + split_identity).encode()).hexdigest()[:16], 16) / (16 ** 16)
                split = "train" if position < 1 - validation - test else "validation" if position < 1 - test else "test"
                record_split(identity, split)
                streams[split].write(json.dumps(record, ensure_ascii=False, allow_nan=False) + "\n")
                counts[split] += 1
                if progress and index % 1000 == 0: progress(split, index + 1)
    finally:
        for stream in streams.values(): stream.close()
    if not counts["train"] or not counts["validation"] or not counts["test"]:
        raise ValueError("provide nonempty training, development and final test data")
    return {"cross_split_matches": overlaps, "splits": counts, "field_mapping": mapping, "split_mode": params.get("split_mode", "preserve"),
            "excluded_training_rows": excluded, "seed": params["seed"],
            "group_column": group, "time_column": order}
