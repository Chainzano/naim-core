"""Use the native speech source checks with portable file publication."""
from collections import Counter
from pathlib import Path
import os

from executor_sdk import artifact, checksum, request, result
from executors.framework_support import FrameworkProgress, checked_input
from progress import atomic_json


def prepare(value):
    from speech_hub import prepare_hub
    parameters = value["parameters"]
    partitions = parameters["partitions"]
    purpose = parameters.get("purpose", "training")
    if purpose not in {"training", "confirmation"}:
        raise ValueError("Unknown speech source purpose.")
    splits = {p["split"] for p in partitions}
    if purpose == "confirmation" and splits != {"test"}:
        raise ValueError("Confirmation sources must contain test partitions only.")
    if purpose == "training" and not {"train", "validation", "test"}.issubset(splits):
        raise ValueError("Keep nonempty official Training, development and test partitions.")
    prefixes = [p["prefix"] for p in partitions]
    if any(a == b or a.startswith(b) or b.startswith(a) for i, a in enumerate(prefixes) for b in prefixes[i + 1:]):
        raise ValueError("Source partition prefixes must not overlap.")
    target = Path(value["output_root"]) / "speech"
    target.mkdir()
    recipe = {**parameters, "type": "hub_speech", "repo_id": parameters["repository"],
              "speaker_namespace": parameters["repository"]}
    job = {"job_id": value["job_id"], "assignment_id": value["assignment_id"],
           "node_name": value["node_name"], "output_root": str(target),
           "training_config": {"dataset_recipe": recipe}}
    prepare_hub(job, FrameworkProgress(value), publish_package=False)
    import json
    words = Counter()
    if purpose == "training":
        with (target / "train.jsonl").open(encoding="utf-8") as reader:
            words.update(word for line in reader if line.strip() for word in json.loads(line)["text"].split())
    atomic_json(target / "words.json", ["<unk>"] + [word for word, _ in words.most_common(parameters["vocabulary_size"]) if word != "<unk>"])
    version_path = target / "dataset-version.json"
    version = json.loads(version_path.read_text())
    version["files"].append({"path": "words.json", "size_bytes": (target / "words.json").stat().st_size, "sha256": checksum(target / "words.json")})
    atomic_json(version_path, version)
    splits = {name: summary["rows"] for name, summary in version["quality"]["splits"].items()}
    return artifact("dataset", target, format="naim-speech-dataset-v1", columns=["audio_path", "text", "language"],
                    splits=splits, source_name=parameters["name"], native_manifest_sha256=checksum(version_path), provenance={
                        "repository": parameters["repository"], "revision": parameters["revision"]})


def mix(value):
    import json
    from speech_mixture import prepare_mixture
    from artifact_identity import dependencies
    sources = checked_input(value, "sources")
    params = value["parameters"]
    names = [source.get("source_name") for source in sources]
    if len(names) != len(set(names)) or set(names) != set(params["sampling_weights"]):
        raise ValueError("Connect each named source once and give every source a sampling weight.")
    specs = []
    for index, source in enumerate(sources):
        marker = Path(source["path"]) / "dataset-version.json"
        version = json.loads(marker.read_text())
        if source.get("native_manifest_sha256") != checksum(marker):
            raise ValueError("A speech source marker changed.")
        name = names[index]
        specs.append({"name": name, "dependency_key": name,
                      "dataset_root": source["path"], "dataset_artifact": {"manifest_sha256": checksum(marker), "version": version["version"]},
                      "sampling_weight": params["sampling_weights"][name], "vocabulary": index == 0,
                      "splits": list(source["splits"])})
    target = Path(value["output_root"]) / "mixture"
    target.mkdir()
    words = None
    if "vocabulary_model" in value["inputs"]:
        model = checked_input(value, "vocabulary_model")
        words = json.loads((Path(model["path"]) / "words.json").read_text())
    recipe = {**params, "sources": specs, "vocabulary_policy": "extend"}
    job = {"job_id": value["job_id"], "assignment_id": value["assignment_id"],
           "node_name": value["node_name"], "output_root": str(target), "training_config": {"dataset_recipe": recipe}}
    prepare_mixture(job, FrameworkProgress(value), publish_package=False, initial_words=words)
    marker = target / "dataset-version.json"
    version = json.loads(marker.read_text())
    counts = {split: sum(source["rows"] for source in rows.values()) for split, rows in version["quality"]["splits"].items()}
    references = dependencies([{"key": name, **{key: source[key] for key in ["kind", "format", "sha256"]}} for name, source in zip(names, sources)])
    return artifact("dataset", target, format="naim-speech-mixture-v1", splits=counts,
                    native_manifest_sha256=checksum(marker), dependencies=references)


def main():
    value = request()
    value["node_name"] = os.environ["NAIM_EXECUTOR_NODE"]
    result({"dataset": mix(value) if value["operation"] == "mix_sources" else prepare(value)})


if __name__ == "__main__":
    main()
