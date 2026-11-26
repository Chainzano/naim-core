# External Inference Contract

`naim-node` exposes a controller-owned plane-scoped inference contract for external clients.
This is the supported external boundary for agent clients such as `maglev`.

Authoritative endpoints:

- `GET /api/v1/planes/<plane>/interaction/status`
- `GET /api/v1/planes/<plane>/interaction/models`
- `POST /api/v1/planes/<plane>/interaction/chat/completions`
- `POST /api/v1/planes/<plane>/interaction/chat/completions/stream`
- `GET /api/v1/planes/<plane>/skills`
- `POST /api/v1/planes/<plane>/skills/<skill_id>/attach`
- `PATCH /api/v1/planes/<plane>/skills/<skill_id>` (binding fields only)
- `DELETE /api/v1/planes/<plane>/skills/<skill_id>` (detach)

The raw plane gateway `/v1/*` is a runtime implementation detail. It is not the supported
external contract.

## Responsibility Split

`naim-node` owns:

- readiness and not-ready semantics
- request normalization and validation
- stable SSE and non-stream transport semantics
- sanitization, failure signaling, and request correlation
- plane/model/session metadata

`maglev` or another external client owns:

- planning and tool orchestration
- repository/file/git/deploy workflows
- retries above the contract layer
- JSON repair beyond the guarantees explicitly documented here

## Request Field Matrix

Supported fields for chat requests:

- `messages`
- `stream`
- `temperature`
- `top_p`
- `max_tokens`
- `preferred_language`
- `model`
- `session_id`
- `skill_ids`
- `auto_skills`
- `response_format`
- `tools`
- `tool_choice`

Controller-owned normalization:

- `model`
  - when absent, `naim-node` injects the plane's active served model
  - when present, it must match the active served model name or root model id
- `response_format`
  - supported only as `{"type":"json_object"}`
  - unsupported variants are rejected explicitly

Ignored or normalized internally:

- plane-level interaction/completion policy from desired state
- semantic completion instructions
- vLLM no-thinking transport shaping
- plane-scoped Skills resolution into a synthesized system instruction block

Explicitly unsupported and rejected:

- `functions`
- `function_call`
- unsupported `response_format` variants

`tools` accepts OpenAI-compatible function definitions. `tool_choice` accepts `none`, `auto`,
`required`, or a named function choice. A tool-call response preserves `message.tool_calls`, a
nullable `message.content`, and `finish_reason=tool_calls`. The controller does not start a text
continuation after a tool call.

## Status Contract

`/interaction/status` is the source of truth for readiness.

Stable top-level fields:

- `ready`
- `degraded`
- `reason`
- `plane_name`
- `plane_mode`
- `active_model_id`
- `served_model_name`
- `completion_policy`
- `long_completion_policy`
- `request_id`
- `naim`

Current `reason` values are controller-owned enums. External clients should branch on `ready`,
`degraded`, and `reason`, not on logs.

Important reasons currently emitted include:

- `ready`
- `plane_mode_compute`
- `plane_not_running`
- `unsupported_local_runtime`
- `no_observation`
- `runtime_start_failed`
- `runtime_status_missing`
- `active_model_missing`
- `worker_group_partial`
- `gateway_not_ready`
- `distributed_bootstrap_pending`
- `inference_not_ready`
- `gateway_target_missing`

When Skills are enabled for the plane, status may also include:

- `skills_enabled`
- `skills_ready`
- `skills_container_name`

## Error Contract

Interaction endpoints return a machine-readable error envelope:

```json
{
  "status": "error",
  "request_id": "req-...",
  "reason": "plane_not_running",
  "plane_name": "qwen35-35b-a3b",
  "served_model_name": "qwen3.5-35b-a3b",
  "active_model_id": "Qwen/...",
  "error": {
    "code": "plane_not_ready",
    "message": "plane interaction target is not ready",
    "retryable": true
  },
  "naim": {
    "request_id": "req-...",
    "plane_name": "qwen35-35b-a3b",
    "served_model_name": "qwen3.5-35b-a3b",
    "active_model_id": "Qwen/..."
  }
}
```

HTTP behavior:

- `400` malformed request or unsupported field
- `404` unknown plane
- `409` interaction disabled, plane not ready, or model mismatch
- `422` malformed or truncated structured output
- `502` upstream invalid response or connection reset
- `503` upstream unavailable / degraded target unavailable
- `504` upstream timeout

Additional machine-readable interaction errors for Skills:

- `409 skills_disabled` when `session_id` or `skill_ids` are supplied for a plane without enabled Skills
- `409 skills_not_ready` when the dedicated `skills-<plane>` service is configured but not reachable yet
- `400 invalid_skill_reference` when `skill_ids` references an unknown or disabled skill

## Streaming Contract

SSE event order:

1. `session_started`
2. `segment_started`
3. `delta`
4. `segment_complete`
5. optional `continuation_started`
6. terminal `session_complete` or `session_failed`
7. compatibility `complete` or `error`
8. final `[DONE]`

Every SSE lifecycle event includes `request_id`. Session-scoped events also include `session_id`.
When Skills are active for a request, `session_started`, `session_complete`, and compatibility
terminal events also include `applied_skills[]`, `auto_applied_skills[]`,
`skill_resolution_mode`, and `skills_session_id`.

A text `delta` event carries visible text in `delta`. A tool-call `delta` event carries the
OpenAI-compatible tool-call fragments in `tool_calls` and an empty text `delta`. The terminal
`complete` event carries the assembled assistant `message`.

Terminal semantics:

- exactly one terminal session event per request
- non-stream and stream surface the same:
  - `completion_status`
  - `stop_reason`
  - `finish_reason`
  - `segment_count`
  - `continuation_count`

## Structured Output

Structured-output transport supports JSON object mode and strict JSON Schema mode:

```json
{
  "response_format": { "type": "json_object" }
}
```

```json
{
  "response_format": {
    "type": "json_schema",
    "json_schema": {
      "name": "result",
      "strict": true,
      "schema": { "type": "object", "properties": {} }
    }
  }
}
```

Behavior:

- `naim-node` shapes the request for JSON-only output
- success is returned only when the final content parses as a JSON object
- truncated structured output returns `422 structured_output_truncated`
- validated `json_object` and `json_schema` formats are forwarded to compatible inference runtimes
  so decoding can be constrained; controller validation remains authoritative
- structured output bypasses natural-language post-processing byte-for-byte, preventing text
  formatting from corrupting JSON strings or decimal numbers before validation
- malformed structured output returns `422 structured_output_malformed`

Legacy `functions` and `function_call` fields are not supported. Use `tools` and `tool_choice`.

## Skills Contract

Canonical Skills content is stored in controller-owned `SkillsFactory`.
The dedicated `skills-<plane>` runtime remains a plane-local materialized copy used during
request-time resolution.

Skill shape in the plane catalog (see `docs/skills-factory.md`):

- `id`, `name`, `group_path`, `internal`
- `current_version`, `blocked_reason`, `kind` (`instructions` or `program`)
- `enabled`, `session_ids[]`, `naim_links[]`, `created_at`, `updated_at`
- `current`: the current version (`usage`, `matchTerms` for instructions; program fields and the
  package file list for programs)
- `chain`: the ancestor versions of a program skill

Resolution behavior for interaction requests:

- only `instructions` skills with a current version and no `blocked_reason` are applied; program
  skills in `skill_ids[]` are skipped without an error
- `skill_ids[]` are resolved first, in request order
- if `skill_ids[]` is absent or empty, `auto_skills` defaults to `true`
- when contextual resolution is enabled, only enabled plane-local skills already materialized in
  `skills-<plane>` are candidates
- `SkillsFactory` is not queried directly during interaction-time resolution
- enabled skills bound to `session_id` are appended next, ordered by `updated_at DESC`
- duplicates are removed by skill id
- each resolved skill is materialized by `naim-node` into a controller-owned system prompt block
- `naim_links[]` are stored as metadata in v1 and are not injected into the prompt

Response metadata when Skills are applied:

- top-level `applied_skills[]`
- top-level `auto_applied_skills[]`
- top-level `skill_resolution_mode`
- top-level `skills_session_id`
- mirrored `applied_skills[]`, `auto_applied_skills[]`, `skill_resolution_mode`, and
  `skills_session_id` inside `session`

Contextual resolution debugging:

- `POST /api/v1/planes/<plane>/skills/resolve-context`
  - accepts `prompt` or `messages[]`
  - returns `skill_resolution_mode`, `candidate_count`, `selected_skill_ids`, `selected_skills`
  - uses only enabled plane-local skills for the current plane

Plane selection and global catalog behavior for `SkillsFactory` are documented in
[skills-factory.md](./skills-factory.md).
