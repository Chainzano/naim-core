"""Closed routes from a serving runtime to its fixed internal controller."""
from __future__ import annotations

import ipaddress
import json
import math
import re
from dataclasses import dataclass
from email import policy as email_policy
from email.parser import BytesParser
from urllib.parse import parse_qsl, urlsplit


class Denied(ValueError):
    pass


PROVIDED_FIELDS = frozenset("""
context_mode messages model temperature top_p max_tokens max_completion_tokens
response_format chat_template_kwargs reasoning_effort presence_penalty frequency_penalty
seed stop top_k min_p repetition_penalty stream stream_options store auto_skills
web_lookup_disabled tools tool_choice parallel_tool_calls include_reasoning
""".split())
SPEECH_FIELDS = frozenset("""
input text language preferred_language voice voice_profile instruct instructions
response_format stream stream_format speed phonemes
""".split())

ASR_FIELDS = frozenset("""
language preferred_language initial_prompt asr_prompt temperature beam_size best_of
condition_on_previous_text no_context no_speech_threshold log_prob_threshold
entropy_threshold suppress_blank max_len split_on_word speech_hints
""".split())
ASR_QUERY_FIELDS = ASR_FIELDS | {"sample_rate", "channels"}
AUDIO_TYPES = frozenset({"audio/wav", "audio/mpeg", "audio/mp4", "audio/flac",
                         "audio/ogg", "application/octet-stream"})
PCM_ENCODINGS = frozenset({"pcm_s16le", "pcm-s16le", "s16le"})


def validate_asr_query(query):
    if any(name not in ASR_QUERY_FIELDS or len(value.encode("utf-8")) > 2000
           for name, value in query):
        raise Denied("Unsupported transcription query")
    values = dict(query)
    if values.get("sample_rate", "16000") != "16000" or values.get("channels", "1") != "1":
        raise Denied("Transcription requires mono 16 kHz PCM")


def validate_asr_multipart(body, content_type):
    if not content_type or "\r" in content_type or "\n" in content_type:
        raise Denied("A multipart content type is required")
    try:
        message = BytesParser(policy=email_policy.default).parsebytes(
            ("MIME-Version: 1.0\r\nContent-Type: " + content_type + "\r\n\r\n").encode("ascii") + body)
        if not message.is_multipart() or message.defects:
            raise Denied("Invalid transcription multipart body")
        files = 0
        counts = {}
        for part in message.iter_parts():
            if (part.is_multipart() or part.defects or part.get_content_disposition() != "form-data" or
                    any(name.lower() not in ("content-disposition", "content-type") for name in part.keys()) or
                    len(part.get_all("Content-Disposition", [])) != 1 or
                    len(part.get_all("Content-Type", [])) > 1):
                raise Denied("Unsupported transcription part")
            name = part.get_param("name", header="Content-Disposition")
            data = part.get_payload(decode=True)
            if not isinstance(data, bytes):
                raise Denied("Invalid transcription part data")
            if name in ("file", "audio"):
                files += 1
                if files != 1 or not data or part.get_filename() is None or part.get_content_type() not in AUDIO_TYPES:
                    raise Denied("One transcription audio file is required")
            else:
                counts[name] = counts.get(name, 0) + 1
                # The existing client can send both aliases for one ASR option.
                if (name not in ASR_FIELDS or part.get_filename() is not None or
                        counts[name] > 2 or len(data) > 2000):
                    raise Denied("Unsupported transcription field")
                data.decode("utf-8")
        if files != 1:
            raise Denied("One transcription audio file is required")
    except (ValueError, UnicodeError, TypeError) as error:
        raise Denied("Invalid transcription multipart body") from error


SKILL_STRING_FIELDS = {"name": 160, "description": 4096, "content": 65536,
                       "output_contract": 8192, "execution_mode": 128,
                       "id": 256, "remote_id": 256, "created_at": 128, "updated_at": 128}
SKILL_ARRAY_FIELDS = {"match_terms": (128, 256), "match_patterns": (32, 256),
                      "tool_groups": (32, 128), "allowed_tools": (128, 128),
                      "session_ids": (64, 256), "naim_links": (64, 1024)}


def validate_skill(data):
    allowed = set(SKILL_STRING_FIELDS) | set(SKILL_ARRAY_FIELDS) | {"enabled", "routing_contract"}
    if set(data) - allowed:
        raise Denied("Unsupported skill fields")
    for name in ("name", "description", "content"):
        if not isinstance(data.get(name), str) or not data[name]:
            raise Denied("Skill name, description and content are required")
    for name, limit in SKILL_STRING_FIELDS.items():
        if name not in data or (name in ("output_contract", "execution_mode") and data[name] is None):
            continue
        if not isinstance(data[name], str) or len(data[name].encode("utf-8")) > limit:
            raise Denied("Invalid skill text")
    for name, (count, limit) in SKILL_ARRAY_FIELDS.items():
        if name in data and (not isinstance(data[name], list) or len(data[name]) > count or
                any(not isinstance(item, str) or not item or len(item.encode("utf-8")) > limit
                    for item in data[name])):
            raise Denied("Invalid skill list")
    if "enabled" in data and type(data["enabled"]) is not bool:
        raise Denied("Invalid skill enabled flag")
    if "routing_contract" in data and (not isinstance(data["routing_contract"], dict) or
            len(json.dumps(data["routing_contract"], ensure_ascii=False).encode("utf-8")) > 65536):
        raise Denied("Invalid skill routing contract")


def unique_object(pairs):
    result = {}
    for name, value in pairs:
        if name in result:
            raise Denied("Duplicate JSON fields are not allowed")
        result[name] = value
    return result


def parse_object(data):
    try:
        def reject_constant(_value):
            raise Denied("JSON constants must be finite")
        result = json.loads(data, object_pairs_hook=unique_object, parse_constant=reject_constant)
        pending = [result]
        while pending:
            item = pending.pop()
            if isinstance(item, str):
                item.encode("utf-8")
            elif isinstance(item, dict):
                pending.extend(item.keys())
                pending.extend(item.values())
            elif isinstance(item, list):
                pending.extend(item)
            elif isinstance(item, float) and not math.isfinite(item):
                raise Denied("JSON numbers must be finite")
    except (ValueError, UnicodeError, RecursionError) as error:
        raise Denied("A JSON object is required") from error
    if not isinstance(result, dict):
        raise Denied("A JSON object is required")
    return result


def require(condition, reason):
    if not condition:
        raise Denied(reason)


def validate_content(content):
    if content is None or isinstance(content, str):
        return
    require(isinstance(content, list), "Expected text, inline parts or null")
    for part in content:
        require(isinstance(part, dict), "Expected an inline content part")
        if part.get("type") == "text":
            require(set(part) == {"type", "text"} and isinstance(part["text"], str), "Invalid text part")
        elif part.get("type") == "image_url":
            require(set(part) == {"type", "image_url"} and isinstance(part["image_url"], dict), "Invalid image part")
            image = part["image_url"]
            require(set(image) <= {"url", "detail"} and isinstance(image.get("url"), str), "Invalid image data")
            url = image["url"]
            marker = url.find(";base64,")
            require(url.startswith("data:image/") and marker >= 0 and marker + 8 < len(url),
                    "External image lookup is disabled; supply inline image bytes")
            if "detail" in image:
                require(image["detail"] in ("auto", "low", "high"), "Invalid image detail")
        else:
            raise Denied("Unsupported inline content type")


def validate_messages(messages):
    require(isinstance(messages, list) and messages, "An explicit transcript is required")
    pending = set()
    for message in messages:
        require(isinstance(message, dict), "Expected a message object")
        role = message.get("role")
        require(role in ("system", "developer", "user", "assistant", "tool"), "Unsupported message role")
        require(set(message) <= {"role", "content", "name", "tool_calls", "tool_call_id"}, "Unsupported message field")
        if "name" in message:
            require(isinstance(message["name"], str), "Invalid message name")
        if "content" in message:
            validate_content(message["content"])
        else:
            require(role == "assistant" and "tool_calls" in message, "Missing message content")
        if role == "tool":
            identity = message.get("tool_call_id")
            require(isinstance(identity, str) and identity in pending, "Tool result has no pending call or repeats a result")
            pending.remove(identity)
        else:
            require("tool_call_id" not in message, "Tool call identity requires the tool role")
        if "tool_calls" not in message:
            continue
        calls = message["tool_calls"]
        require(role == "assistant" and isinstance(calls, list) and calls, "Invalid tool call batch")
        for call in calls:
            require(isinstance(call, dict) and set(call) == {"id", "type", "function"} and
                    isinstance(call["id"], str) and call["id"] and call["type"] == "function" and
                    isinstance(call["function"], dict), "Invalid function call")
            function = call["function"]
            require(set(function) == {"name", "arguments"} and isinstance(function["name"], str) and
                    function["name"] and isinstance(function["arguments"], str), "Invalid literal function intent")
            require(call["id"] not in pending, "Call identity is already pending")
            pending.add(call["id"])
    require(not pending, "Supply one result for each pending tool call before inference")


def validate_tools(data):
    if "tools" in data:
        require(isinstance(data["tools"], list), "Expected a tool array")
        for tool in data["tools"]:
            require(isinstance(tool, dict) and tool.get("type") == "function" and
                    isinstance(tool.get("function"), dict), "Expected a function descriptor")
            function = tool["function"]
            require(isinstance(function.get("name"), str) and function["name"], "Expected a function name")
            for name, kind in (("parameters", dict), ("description", str), ("strict", bool)):
                if name in function:
                    require(isinstance(function[name], kind), "Invalid function descriptor field")
    if "tool_choice" in data:
        choice = data["tool_choice"]
        named = (isinstance(choice, dict) and choice.get("type") == "function" and
                 isinstance(choice.get("function"), dict) and
                 isinstance(choice["function"].get("name"), str) and choice["function"]["name"])
        require(choice in ("auto", "none", "required") or named, "Invalid tool choice")
    if "parallel_tool_calls" in data:
        require(type(data["parallel_tool_calls"]) is bool, "Invalid parallel tool flag")


@dataclass(frozen=True)
class Route:
    kind: str
    path: str
    require_ack: bool = False
    stream: bool = False
    credential: str = "plane"
    subject_required: bool = False


class Policy:
    def __init__(self, config):
        self.plane = config["plane"]
        if not isinstance(self.plane, str) or not re.fullmatch(r"[A-Za-z0-9_-]{1,128}", self.plane):
            raise Denied("Invalid fixed plane")
        self.prefix = "/api/v1/planes/" + self.plane
        target = urlsplit(config["controller"])
        try:
            address = ipaddress.ip_address(target.hostname or "")
        except ValueError as error:
            raise Denied("The controller must have an operator-pinned IP address") from error
        if (target.scheme not in ("http", "https") or target.username or target.password
                or target.path not in ("", "/") or target.query or target.fragment
                or address.is_unspecified or address.is_multicast or address.is_global
                or address.is_link_local or address.is_reserved):
            raise Denied("Invalid fixed internal controller")
        self.controller = config["controller"].rstrip("/")
        if not isinstance(config["accepted_models"], list):
            raise Denied("Operator model selection must be a list")
        if not all(isinstance(model, str) and model for model in config["accepted_models"]):
            raise Denied("Invalid operator model selection")
        self.models = frozenset(config["accepted_models"])
        self.max_request_bytes = config["max_request_bytes"]
        self.max_duration_seconds = config["max_duration_seconds"]
        self.max_connections = config["max_connections"]
        self.max_response_bytes = config["max_response_bytes"]
        if any(type(value) not in (int, float) or not math.isfinite(value) or value <= 0 for value in
               (self.max_request_bytes, self.max_duration_seconds, self.max_connections,
                self.max_response_bytes)):
            raise Denied("Operator resource limits are required")
        if any(type(value) is not int for value in
               (self.max_request_bytes, self.max_connections, self.max_response_bytes)):
            raise Denied("Byte and connection limits must be integers")

    def route(self, method, raw_path, body, content_type, content_type_header=None):
        try:
            target = urlsplit(raw_path)
            query = parse_qsl(target.query, keep_blank_values=True, strict_parsing=True)
        except ValueError as error:
            raise Denied("Unsupported serving route") from error
        if (target.scheme or target.netloc or target.fragment or "%" in target.path
                or "//" in target.path or any(part in (".", "..") for part in target.path.split("/"))):
            raise Denied("Unsupported serving route")
        path = target.path
        if len(dict(query)) != len(query):
            raise Denied("Duplicate query fields are not allowed")
        listener = self.prefix + "/voice-listener"
        if method == "POST" and path == listener + "/transcribe/pcm":
            validate_asr_query(query)
            if content_type != "audio/pcm" or not body or len(body) % 2:
                raise Denied("Complete signed 16-bit PCM samples are required")
            return Route("asr_pcm", raw_path)
        if method == "POST" and path == listener + "/transcribe":
            validate_asr_query(query)
            if content_type != "multipart/form-data":
                raise Denied("Transcription requires an audio multipart body")
            validate_asr_multipart(body, content_type_header)
            return Route("asr_file", raw_path)
        if method == "GET":
            if body:
                raise Denied("Read routes do not accept a body")
            if path in ("/api/v1/health", self.prefix, "/api/v1/host-health") and not query:
                return Route("internal_read", path, credential="observe")
            if path in (self.prefix + "/interaction/status",
                        self.prefix + "/interaction/models", self.prefix + "/skills",
                        self.prefix + "/voice-maker/status", self.prefix + "/voice-maker/health",
                        self.prefix + "/voice-maker/audio/voices", self.prefix + "/voice-listener/status",
                        self.prefix + "/voice-listener/health") and not query:
                return Route("internal_read", path)
            if path == self.prefix + "/webgateway/status" and not query:
                return Route("public_status", path, subject_required=True)
            history = self.prefix + "/interaction/sessions"
            if not query and (path == history or
                    (path.startswith(history + "/") and
                     re.fullmatch(r"[A-Za-z0-9_-]{1,128}", path[len(history) + 1:]) and
                     path[len(history) + 1:] != "search")):
                return Route("history_read", path, subject_required=True)
            telemetry = {"/api/v1/telemetry/snapshot": {"plane": self.plane, "history_seconds": "60"},
                         "/api/v1/telemetry/health": {"plane": self.plane},
                         "/api/v1/host-observations": {"plane": self.plane}}
            if path in telemetry and dict(query) == telemetry[path]:
                return Route("internal_read", raw_path, credential="observe")
        web = self.prefix + "/webgateway/"
        if (method == "POST" and not query and content_type == "application/json" and
                path in tuple(web + name for name in ("research", "search", "fetch", "revoke"))):
            data = parse_object(body)
            require(isinstance(data.get("egress_authorization"), dict) and data["egress_authorization"],
                    "An explicit outbound authority is required")
            operation = path[len(web):]
            fields = {"research": {"seed", "searchKind", "egress_authorization"},
                      "search": {"query", "kind", "limit", "egress_authorization"},
                      "fetch": {"url", "rendered", "egress_authorization"},
                      "revoke": {"egress_authorization"}}[operation]
            require(set(data) <= fields, "Unsupported public operation field")
            if operation in ("research", "search"):
                text = data.get("seed" if operation == "research" else "query")
                require(isinstance(text, str) and text and len(text.encode("utf-8")) <= 1024,
                        "An exact public search text is required")
                kind = data.get("searchKind" if operation == "research" else "kind", "web")
                require(kind in ("web", "images"), "Invalid public search kind")
                if operation == "research":
                    require(set(data) == fields, "Research requires an explicit search kind")
                if "limit" in data:
                    require(type(data["limit"]) is int and 1 <= data["limit"] <= 20,
                            "Invalid public result limit")
            elif operation == "fetch":
                require(isinstance(data.get("url"), str) and data["url"] and
                        len(data["url"].encode("utf-8")) <= 8192, "An exact public URL is required")
                if "rendered" in data:
                    require(type(data["rendered"]) is bool, "Invalid rendering flag")
            # This forwards unchanged bytes only to the pinned Controller.
            # WebGateway and the broker still verify signature, current issuer,
            # exact seed/URL, expiry, DNS and the actual network destination.
            return Route("public_revoke" if operation == "revoke" else "public_read",
                         path, subject_required=True)
        sync = self.prefix + "/knowledge-vault/client-sync/"
        if (method == "POST" and not query and content_type == "application/json" and
                path in (sync + "export", sync + "push")):
            data = parse_object(body)
            if path.endswith("/export"):
                if set(data) - {"include_blocks", "include_relations", "limit",
                                "block_start_after", "relation_start_after"}:
                    raise Denied("Unsupported knowledge export field")
                for name in ("include_blocks", "include_relations"):
                    if name in data and type(data[name]) is not bool:
                        raise Denied("Invalid knowledge export flag")
                if "limit" in data and (type(data["limit"]) is not int or not 1 <= data["limit"] <= 1000):
                    raise Denied("Invalid knowledge page limit")
                for name in ("block_start_after", "relation_start_after"):
                    if name in data and not isinstance(data[name], str):
                        raise Denied("Invalid knowledge cursor")
            else:
                if set(data) != {"writes"} or not isinstance(data["writes"], list):
                    raise Denied("Knowledge writes are required")
                for write in data["writes"]:
                    if (not isinstance(write, dict) or
                            set(write) - {"outbox_id", "entity_type", "entity_id", "operation", "base_hash", "payload"} or
                            not isinstance(write.get("outbox_id"), str) or not write["outbox_id"] or
                            write.get("entity_type") not in ("kv_block", "kv_relation") or
                            not isinstance(write.get("entity_id"), str) or not write["entity_id"] or
                            write.get("operation", "upsert") not in ("upsert", "delete") or
                            not isinstance(write.get("base_hash", ""), str) or
                            not isinstance(write.get("payload", {}), dict)):
                        raise Denied("Invalid knowledge write")
            return Route("knowledge_sync", path, subject_required=True)
        skills = self.prefix + "/skills"
        if method == "POST" and path == skills and not query and content_type == "application/json":
            validate_skill(parse_object(body))
            return Route("skill_sync_write", path)
        if (method == "DELETE" and not query and not body and path.startswith(skills + "/") and
                re.fullmatch(r"[A-Za-z0-9_.:-]{1,256}", path[len(skills) + 1:])):
            return Route("skill_sync_delete", path)
        if method == "POST" and path in (self.prefix + "/interaction/chat/completions",
                                          self.prefix + "/interaction/chat/completions/stream",
                                          self.prefix + "/interaction/chat/completions/prepare") and not query:
            if content_type != "application/json":
                raise Denied("Interaction requires JSON")
            data = parse_object(body)
            if (set(data) - PROVIDED_FIELDS or data.get("context_mode") != "provided_only"
                    or data.get("store") is not False or data.get("auto_skills") is not False
                    or data.get("web_lookup_disabled") is not True):
                raise Denied("Provided context is required")
            if "model" in data and (not isinstance(data["model"], str) or data["model"] not in self.models):
                raise Denied("The selected model is not admitted")
            validate_messages(data.get("messages"))
            validate_tools(data)
            if "stream" in data and type(data["stream"]) is not bool:
                raise Denied("Invalid stream flag")
            if "include_reasoning" in data and type(data["include_reasoning"]) is not bool:
                raise Denied("Invalid reasoning flag")
            if "stream_options" in data:
                options = data["stream_options"]
                if (not isinstance(options, dict) or set(options) != {"include_usage"}
                        or type(options["include_usage"]) is not bool):
                    raise Denied("Invalid stream options")
            prepare = path.endswith("/prepare")
            if prepare and (data.get("stream", False) or "stream_options" in data):
                raise Denied("Preparation cannot request a stream")
            return Route("interaction_prepare" if prepare else "interaction", path,
                         True, data.get("stream", False) or path.endswith("/stream"))
        if method == "POST" and not query and content_type == "application/json":
            if path == self.prefix + "/voice-maker/audio/speech":
                data = parse_object(body)
                if (set(data) - SPEECH_FIELDS or not isinstance(data.get("input", data.get("text")), str)):
                    raise Denied("Unsupported speech request")
                return Route("speech", path)
            if path == self.prefix + "/voice-maker/audio/alignment":
                data = parse_object(body)
                if (set(data) - {"text", "language", "sampleRate", "pcmBase64", "phonemes"}
                        or not isinstance(data.get("text"), str) or not isinstance(data.get("pcmBase64"), str)):
                    raise Denied("Unsupported alignment request")
                return Route("alignment", path)
        # No admin, model acquisition, arbitrary URL, auth refresh or CONNECT route.
        raise Denied("Unsupported serving route")
