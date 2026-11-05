"""Independent synthetic UI evaluation. Images stay in memory on every path."""
import argparse
import hashlib
import json
from pathlib import Path
import statistics
import time

from model import VisionModel
import model as model_module
from protocol import MODEL_ID, MODEL_REVISION
from structural_cases import cases, render, score_structure


def contains(box, target):
    x, y = (box[0]+box[2])/2, (box[1]+box[3])/2
    return target[0] <= x <= target[2] and target[1] <= y <= target[3]


def aggregate(rows):
    result = {}
    for split in ("development", "control"):
        selected = [r for r in rows if r["split"] == split]
        structures = [r["score"] for r in selected if r["operation"] == "structure"]
        counts = {key: sum(s[key] for s in structures) for key in
                  ("truth", "predicted", "matched", "roleCorrect", "relationTotal", "relationCorrect", "stateTotal", "stateCorrect")}
        precision = counts["matched"]/max(1, counts["predicted"])
        recall = counts["matched"]/max(1, counts["truth"])
        positive = [r for r in selected if r["operation"] in ("named", "related")]
        negative = [r for r in selected if r["operation"] == "absent"]
        times = sorted(r["seconds"] for r in selected)
        metrics = {**counts, "precision": precision, "recall": recall,
                   "f1": 2*precision*recall/max(1e-12, precision+recall),
                   "roleAccuracy": counts["roleCorrect"]/max(1, counts["truth"]),
                   "relationAccuracy": counts["relationCorrect"]/max(1, counts["relationTotal"]),
                   "stateAccuracy": counts["stateCorrect"]/max(1, counts["stateTotal"]),
                   "pointAccuracy": sum(r["passed"] for r in positive)/max(1, len(positive)),
                   "falseAbsent": sum(not r["passed"] for r in negative),
                   "errors": sum("errorType" in r for r in selected),
                   "requests": len(selected), "p50Seconds": statistics.median(times) if times else None,
                   "p95Seconds": times[min(len(times)-1, int(len(times)*0.95))] if times else None}
        metrics["gatePassed"] = bool(len(structures) == 80 and len(negative) == 80
            and metrics["f1"] >= .95 and metrics["roleAccuracy"] >= .95
            and metrics["relationAccuracy"] >= .90 and metrics["pointAccuracy"] >= .98
            and metrics["falseAbsent"] == 0 and metrics["errors"] == 0)
        result[split] = metrics
    return result


def run(root, selection="all", limit=0):
    # Only this generated-input evaluator may retain a model response for diagnosis.
    # The private service never enables this hook.
    rejected = []
    original_response = model_module.response
    def checked_response(text, **options):
        try:
            return original_response(text, **options)
        except ValueError:
            rejected[:] = [text[:2048]]
            raise
    model_module.response = checked_response
    started = time.monotonic()
    model = VisionModel(root)
    loaded = time.monotonic()-started
    rows = []
    chosen = [c for c in cases() if selection == "all" or c["split"] == selection]
    if limit:
        chosen = chosen[:limit]
    for case in chosen:
        png, truth, wanted, subject = render(case)
        named = [n for n in truth if n["label"] == wanted["label"]]
        for operation, query, expected in (
            ("structure", "Describe the complete visible UI structure and relationships.", truth),
            ("named", "Locate the UI element with the visible label or value " + wanted["label"] + ".", named),
            ("related", "Locate " + subject + ".", [wanted]),
            ("absent", "Locate the Buy cryptocurrency button, if it is present.", [])):
            if next(int(x.split()[1])*1024 for x in Path('/proc/meminfo').read_text().splitlines()
                    if x.startswith('MemAvailable:')) < 4*1024**3:
                raise RuntimeError("host_memory_reserve_reached")
            tick = time.monotonic()
            rejected.clear()
            row = {**case, "operation": operation}
            try:
                output = model.predict({"operation": "structure" if operation == "structure" else "locate", "query": query}, png)
                targets = output["result"]["targets"]
                row.update({"result": output["result"], "peakAllocatedBytes": output["peakAllocatedBytes"],
                            "peakReservedBytes": output["peakReservedBytes"]})
                if operation == "structure":
                    row["score"] = score_structure(truth, targets)
                else:
                    row["passed"] = (not targets if not expected else bool(targets) and
                        all(any(contains(t["box"], a["box"]) for a in expected) for t in targets))
            except Exception as error:
                # Fixed generated input only. Provider bodies are never needed for a failure report.
                row["errorType"] = type(error).__name__
                row["errorCode"] = str(error)[:256]
                if rejected:
                    row["syntheticResponsePrefix"] = rejected[0]
                row["passed"] = False
                if operation == "structure":
                    row["score"] = score_structure(truth, [])
            row["seconds"] = round(time.monotonic()-tick, 3)
            rows.append(row)
            print("STRUCTURAL_CASE="+json.dumps(row, ensure_ascii=True), flush=True)
        del png
    digest = hashlib.sha256()
    for name in ("model.py", "protocol.py", "structural_cases.py", "qualify_structural.py", "model.lock.json"):
        digest.update((Path(__file__).parent/name).read_bytes())
    summary = {"model": MODEL_ID, "revision": MODEL_REVISION, "runtimeSha256": digest.hexdigest(),
               "loadSeconds": round(loaded, 3), "imageFilesWritten": False,
               "caseCount": len(chosen), "metrics": aggregate(rows)}
    print("STRUCTURAL_SUMMARY="+json.dumps(summary, ensure_ascii=True), flush=True)
    return summary


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--model-root", required=True)
    parser.add_argument("--split", choices=("all", "development", "control"), default="all")
    parser.add_argument("--limit", type=int, default=0)
    args = parser.parse_args()
    if args.limit < 0:
        parser.error("limit must be nonnegative")
    result = run(args.model_root, args.split, args.limit)
    raise SystemExit(0 if result["metrics"]["control"]["gatePassed"] else 2)
