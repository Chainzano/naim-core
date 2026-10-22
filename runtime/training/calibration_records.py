"""Retain checked development predictions across interrupted calibrations."""
import hashlib
import json
from pathlib import Path


def encoded(value):
    return json.dumps(value, sort_keys=True, ensure_ascii=False, allow_nan=False)


class CalibrationRecords:
    def __init__(self, root, identity, previous_root=None):
        self.path = Path(root) / "calibration-records.jsonl"
        self.header = {"schema_version": 1, "identity": identity}
        self.previous_path = Path(previous_root) / self.path.name if previous_root else None
        self.previous = self.writer = None

    def __enter__(self):
        if self.previous_path and self.previous_path.is_file():
            self.previous = self.previous_path.open(encoding="utf-8")
            if json.loads(self.previous.readline()) != self.header:
                self.previous.close()
                self.previous = None
        try:
            self.writer = self.path.open("x", encoding="utf-8")
            self.writer.write(encoded(self.header) + "\n")
            self.writer.flush()
        except BaseException:
            if self.previous:
                self.previous.close()
            raise
        return self

    def read(self, index, row, count):
        if not self.previous:
            return None
        line = self.previous.readline()
        # An interrupted append cannot count as a completed recording.
        if not line or not line.endswith("\n"):
            self.previous.close()
            self.previous = None
            return None
        saved = json.loads(line)
        checksum = saved.pop("sha256")
        if checksum != hashlib.sha256(encoded(saved).encode()).hexdigest() or saved["index"] != index:
            raise ValueError("saved calibration recording checksum or order changed")
        records = saved["records"]
        expected = {"reference": row["text"], "language": row["language"],
                    "subset": row.get("subset", "unspecified"),
                    "score_id": hashlib.sha256(row["audio_path"].encode()).hexdigest()}
        if len(records) != count or any(not isinstance(item.get("hypothesis"), str) or
                any(item.get(key) != value for key, value in expected.items()) for item in records):
            raise ValueError("saved calibration recording differs from the development input")
        return records

    def write(self, index, records):
        value = {"index": index, "records": records}
        self.writer.write(encoded({**value, "sha256": hashlib.sha256(encoded(value).encode()).hexdigest()}) + "\n")
        self.writer.flush()

    def __exit__(self, *args):
        if self.previous:
            self.previous.close()
        self.writer.close()
