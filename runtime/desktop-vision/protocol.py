"""Bounded, in-memory requests for the private desktop vision runtime."""
import base64
import json
import math
import struct

MODEL_ID = "Qwen/Qwen3-VL-2B-Instruct"
MODEL_REVISION = "89644892e4d85e24eaac8bacfd4f463576704203"
MAX_BODY = 8 * 1024 * 1024
MAX_PIXELS = 16 * 1024 * 1024
ROLES = frozenset({"button", "edit", "checkbox", "radio", "combo", "tab",
                   "menu", "menu_item", "list", "list_item", "tree", "tree_item",
                   "table", "cell", "label", "toolbar", "group", "dialog",
                   "document", "scroll_area", "custom", "unknown"})
STATES = frozenset({"enabled", "selected", "checked", "expanded", "focused", "readOnly"})


def identity(value):
    if (not isinstance(value, str) or not 1 <= len(value) <= 160
            or any(c not in "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.:" for c in value)):
        raise ValueError("invalid_identity")
    return value


def request(value):
    required = {"requestId", "deviceId", "privacyEpoch", "contextId", "operation", "query", "image"}
    if not isinstance(value, dict) or set(value) != required:
        raise ValueError("invalid_request_fields")
    for field in ["requestId", "deviceId", "contextId"]:
        identity(value[field])
    if type(value["privacyEpoch"]) is not int or not 0 < value["privacyEpoch"] < 2**64:
        raise ValueError("invalid_privacy_epoch")
    if value["operation"] not in ["read", "locate", "structure"]:
        raise ValueError("unsupported_operation")
    if not isinstance(value["query"], str) or not 1 <= len(value["query"].encode()) <= 4096:
        raise ValueError("invalid_query")
    encoded = value["image"]
    if not isinstance(encoded, str) or not 1 <= len(encoded) <= MAX_BODY:
        raise ValueError("invalid_image")
    try:
        image = base64.b64decode(encoded, validate=True)
    except (ValueError, UnicodeError) as error:
        raise ValueError("invalid_image_encoding") from error
    if len(image) < 33 or image[:8] != b"\x89PNG\r\n\x1a\n" or image[12:16] != b"IHDR":
        raise ValueError("png_required")
    width, height = struct.unpack("!II", image[16:24])
    if not width or not height or width * height > MAX_PIXELS:
        raise ValueError("image_dimensions_exceeded")
    metadata = {k: value[k] for k in required - {"image"}}
    return metadata, image


def response(text, *, coordinate_scale=1, operation="locate"):
    if not isinstance(text, str) or len(text.encode()) > 65536:
        raise ValueError("invalid_model_response")
    # Accept only one exact JSON fence, without prose or additional blocks.
    text = text.strip()
    if text.startswith("```json\n") and text.endswith("\n```"):
        text = text[8:-4]
    # The runtime accepts data, never model-generated executable actions.
    value = json.loads(text)
    if not isinstance(value, dict) or set(value) != {"text", "targets"}:
        raise ValueError("invalid_model_response_fields")
    if not isinstance(value["text"], str) or len(value["text"].encode()) > 32768:
        raise ValueError("invalid_visible_text")
    if not isinstance(value["targets"], list) or len(value["targets"]) > 32:
        raise ValueError("too_many_targets")
    if coordinate_scale not in [1, 1000]:
        raise ValueError("unsupported_coordinate_scale")
    structured = operation == "structure"
    fields = {"id", "label", "role", "box", "parentId", "labelForId", "states"} if structured else {"label", "box"}
    identifiers = set()
    for target in value["targets"]:
        if not isinstance(target, dict) or set(target) != fields:
            raise ValueError("invalid_target")
        if not isinstance(target["label"], str) or not 1 <= len(target["label"].encode()) <= 1024:
            raise ValueError("invalid_target_label")
        box = target["box"]
        if (not isinstance(box, list) or len(box) != 4 or any(
                type(v) not in [int, float] or not math.isfinite(v)
                or not 0 <= v <= coordinate_scale for v in box)
                or box[0] >= box[2] or box[1] >= box[3]):
            raise ValueError("invalid_target_box")
        target["box"] = [v / coordinate_scale for v in box]
        if structured:
            identifier = identity(target["id"])
            if identifier in identifiers or not isinstance(target["role"], str) or target["role"] not in ROLES:
                raise ValueError("invalid_structure_identity_or_role")
            identifiers.add(identifier)
            if (not isinstance(target["states"], dict) or set(target["states"]) - STATES
                    or any(v is not None and type(v) is not bool for v in target["states"].values())):
                raise ValueError("invalid_structure_state")
            for relation in ["parentId", "labelForId"]:
                if target[relation] is not None:
                    identity(target[relation])
    if structured:
        by_id = {target["id"]: target for target in value["targets"]}
        for target in value["targets"]:
            for relation in ["parentId", "labelForId"]:
                reference = target[relation]
                if reference is not None and (reference not in identifiers or reference == target["id"]):
                    raise ValueError("invalid_structure_reference")
            seen = {target["id"]}
            parent = target["parentId"]
            while parent is not None:
                if parent in seen or len(seen) > 10:
                    raise ValueError("invalid_structure_hierarchy")
                seen.add(parent)
                parent = by_id[parent]["parentId"]
    return value
