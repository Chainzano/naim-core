"""Shared acceptance methods for every registered model family."""
from executors.core_manifest import field, operation, port


def build(image):
    limit = {"type": "object", "additionalProperties": False, "required": ["input", "metric", "operator", "target"], "properties": {
        "input": field("Measured report", "The complete model check to compare with this limit.", enum=["quality", "additional_quality", "device"], default="quality"),
        "metric": field("Metric path", "A numeric field in the report, such as evaluation.wer. Use the report's exact field path.", minLength=1),
        "operator": field("Limit direction", "Choose at most for error and latency, or at least for accuracy and throughput.", enum=["lte", "gte"], default="lte"),
        "target": field("Target", "The numeric limit in the same units as the measured report.", "number")}}
    op = operation("acceptance", "Check model acceptance", "Compare complete exact-model results with explicit quality and performance limits. Missing target loading keeps the model experimental.",
                   [port("model", "model", "Model package", "The checked model to save."),
                    port("quality", "report", "Quality check", "A complete check for these exact weights."),
                    port("additional_quality", "report", "Additional quality check", "Optional independent complete check.", required=False),
                    port("device", "report", "Target device check", "Complete loading and performance results for these weights.", required=False)],
                   [port("checks", "report", "Model acceptance", "Acceptance state, policy, measurements and reasons.")],
                   {"target_node": field("Target node", "Require verified model loading on this node.", default=""),
                    "limits": field("Acceptance limits", "Set the required quality and performance limits. An unmet limit saves an experimental model.", "array", items=limit, minItems=1, maxItems=100)},
                   ["limits"], category="verify", entrypoint=["python3", "-m", "executors.acceptance"])
    return {"schema_version": 1, "id": "naim-checks", "version": "5", "label": "NAIM model acceptance",
            "description": "Explicit quality, performance and target loading acceptance for any model family.",
            "image": image, "families": ["any"], "operations": [op]}
