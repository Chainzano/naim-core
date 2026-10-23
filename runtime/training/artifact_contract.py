"""Shared data requirements for executor ports and saved artifact descriptors."""

# These fields describe a copy, graph selection or transport, not immutable content.
LOCATION_FIELDS = frozenset({"path", "path_kind", "manifest_path", "manifest_sha256",
    "artifact_relative_path", "manifest_relative_path", "storage_publication",
    "node_name", "verified_node", "transfer", "dependency_bindings",
    "producer_job_id", "assignment_id", "observations", "workflow_run_id",
    "workflow_stage_id", "workflow_output_key", "workflow_result_id"})


def manifest_document(value):
    return {key: item for key, item in value.items() if key not in LOCATION_FIELDS}


def validate_descriptor_metadata(document, value):
    for key in ["artifact_contract_version", "dependencies", "kind", "format", "columns", "splits", "family", "profile_only", "dataset_id", "source_model_id", "source_job_id", "dataset_manifest_sha256", "native_manifest_sha256"]:
        if document.get(key) != value.get(key):
            raise ValueError("artifact descriptor differs from its checked manifest: " + key)


def validate_port(value, port):
    if port.get("multiple", False):
        if not isinstance(value, list) or len(value) > 256 or (port.get("required", True) and not value):
            raise ValueError("artifact input needs a bounded list: " + port["key"])
        for item in value:
            validate_port(item, {**port, "multiple": False})
        return value
    if not isinstance(value, dict):
        raise ValueError("artifact descriptor must be an object: " + port["key"])
    accepted = port.get("accepts", [port["type"]])
    if port["type"] != "artifact" and value.get("kind") not in accepted:
        raise ValueError("incompatible artifact kind: " + port["key"])
    formats = port.get("formats", [])
    if formats and value.get("format") not in formats:
        raise ValueError("incompatible artifact format for " + port["key"] + "; expected " + ", ".join(formats))
    columns = set(port.get("columns", []))
    if columns - set(value.get("columns", [])):
        raise ValueError("artifact is missing required columns: " + port["key"])
    splits = port.get("splits", [])
    if any(not value.get("splits", {}).get(split, 0) for split in splits):
        raise ValueError("artifact is missing a nonempty required split: " + port["key"])
    return value
