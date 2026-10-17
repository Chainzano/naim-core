"""Reject leakage and irregular time series before forecast model work."""
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from executors.forecasting import frames


class ForecastDataTests(unittest.TestCase):
    def test_regular_chronological_splits_and_invalid_boundaries(self):
        with tempfile.TemporaryDirectory() as temp, patch("executors.framework_support.stopped", return_value=False):
            root = Path(temp)
            rows = {split: [{"item_id": "meter", "timestamp": f"2026-10-01T{hour:02d}:00:00Z", "target": hour} for hour in hours]
                    for split, hours in [("train", range(8)), ("validation", range(8, 12)), ("test", range(12, 16))]}
            def write():
                for split, values in rows.items():
                    (root / (split + ".jsonl")).write_text("".join(json.dumps(row) + "\n" for row in values))
            write()
            checked = frames({"path": str(root)}, "h")
            self.assertEqual({split: len(frame) for split, frame in checked.items()}, {"train": 8, "validation": 4, "test": 4})
            original = dict(rows["test"][0])
            for timestamp, message in [("2026-10-01T10:00:00Z", "chronological"), ("2026-10-01T12:30:00Z", "regular")]:
                rows["test"][0]["timestamp"] = timestamp
                write()
                with self.assertRaisesRegex(ValueError, message):
                    frames({"path": str(root)}, "h")
            rows["test"][0] = original
            rows["test"][0]["target"] = float("inf")
            write()
            with self.assertRaisesRegex(ValueError, "finite"):
                frames({"path": str(root)}, "h")


if __name__ == "__main__":
    unittest.main()
