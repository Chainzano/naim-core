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
- `conversation_key`: the conversation of a request with `store=false` (1 to 128 characters
  `A-Z a-z 0-9 . _ : -`; else `400 conversation_key_invalid`). Only requests with this key get
  the notices of the background skill jobs that such a request started ("Skill creation").
  It is also allowed in a `provided_only` request. The controller removes it before the runtime.
- `skill_ids`
- `auto_skills`
- `response_format`
- `tools`
- `tool_choice`
- `naim_ctx`

Controller-owned normalization:

- `model`
  - when absent, `naim-node` injects the plane's active served model
  - when present, it must match the active served model name or root model id
- `response_format`
  - supported only as `{"type":"json_object"}`
  - unsupported variants are rejected explicitly
  - a request with `response_format` gets no plane tools (skills); its own `tools` stay. A managed
    request calls the skills without the schema and then gets a schema round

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

The plane owns the tool names `skill_read`, `skill_run`, `skill_draft`, `skill_revoke`,
`skill_create_background`, `naim_ctx` and `naim_skill_exec`. A client tool with one of these names
is rejected with `400 reserved_plane_tool` (`default` and `public-v1`). `naim_ctx` and
`naim_skill_exec` are plane-issued client calls: they are never in `tools[]`.

A `provided_only` request (the client gives the whole context; `auto_skills` stays off) can
carry `naim_ctx` and `skill_ids`. The plane then adds only: the explicit `skill_ids[]`
instructions skills (the same `Skill:` / `Instructions:` block and the same rules as other
requests: an attached, enabled skill with an approved current instructions version), and its
plane tools with the program skill index and their rules. These texts come in one system
message before the messages of the client, which stay unchanged and in their order. No other context is added (no plane system
prompt, knowledge, browsing or language text), and no internal key reaches the model. The
client fields are checked before the controller adds its internal keys (`_naim*`); a client
request that sends such a key itself gets `400 invalid_context_mode`. The trusted envelope from
the controller to the interaction runtime carries these keys, and the runtime checks only the
client fields of it; a raw request to the runtime keeps the client check.

`naim_ctx` declares the context operations of program skills that the client does itself and
its program executor:

```json
{"capabilities": ["files", "devices"],
 "executor": {"runtime": "python-3.13", "libs": "naim-skill-libs-2026.11",
              "sandbox": "seatbelt", "maxPackageBytes": 4194304}}
```

`capabilities` is any unique subset of `files`, `devices`, `ui` (absent means none). `executor` is
optional; its keys are exact, `sandbox` is `appcontainer`, `bubblewrap` or `seatbelt`, and
`maxPackageBytes` (all package blobs of the chain) is 1 MiB to 64 MiB. Other keys or values give
`400 malformed_request` (`details.field` names `naim_ctx`, `naim_ctx.capabilities` or
`naim_ctx.executor`). An unknown `runtime` or `libs` is not an error: the executor is then not
used. See "Plane Tools" and "Client executor".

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
OpenAI-compatible tool-call fragments in `tool_calls` and an empty text `delta`. Fragments of the
plane tools (see "Plane Tools") are not sent, and the sent calls have the indexes 0, 1, 2…
without gaps. The text that the model streams in a plane round stays in the answer. The terminal
`complete` event carries the assembled assistant `message`.

`progress` events carry a runtime `phase`. Clients skip unknown phases. Phases: `context_ready`,
`model`, `skill_authoring` while the model creates a skill (see "Skill creation"), and `skill_run`
while a program skill runs:

```json
{"request_id": "...", "session_id": "...", "source": "runtime", "phase": "skill_run",
 "skillId": "csv-report", "version": 3, "stage": "started", "percent": null}
```

The controller sends one `skill_run` event with `stage: "started"` when each program run starts and
one event per stage that the program reports (`ctx.progress(stage, percent)`). In `public-v1` the
same data comes as `response.progress` with `phase: "skill_run"`.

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
- `naim.skill_authoring[]` when background skill creation jobs of the session finished (see "Skill
  creation")
- mirrored `applied_skills[]`, `auto_applied_skills[]`, `skill_resolution_mode`, and
  `skills_session_id` inside `session`

Contextual resolution debugging:

- `POST /api/v1/planes/<plane>/skills/resolve-context`
  - accepts `prompt` or `messages[]`
  - returns `skill_resolution_mode`, `candidate_count`, `selected_skill_ids`, `selected_skills`
  - uses only enabled plane-local skills for the current plane

Plane selection and global catalog behavior for `SkillsFactory` are documented in
[skills-factory.md](./skills-factory.md).

## Plane Tools

When the plane has `skills.programs.enabled=true` and at least one attached, enabled program skill
with an approved current version and no `blocked_reason`, the controller adds two hidden tools to
each model call and a skill index to the system prompt (one line per skill: id, name, first text
line of its usage). The tools of skill creation are in "Skill creation":

- `skill_read {"skillId"}` returns `{"skillId","version","name","usage","inputSchema","effects",
  "ctxGroups"}`.
- `skill_run {"skillId","version"?,"arguments":{}}` runs the program skill (default: the current
  version) and returns `{"status","data","message","evidence","receipt"}` or
  `{"error":"<code>","message","receipt"?}`. The receipt is `{"skillCallId","skillId","version",
  "packageSha256","durationMs","placement","ctxReceipts":[...]}`; a device run also has
  `executor`.

`skill_run` checks: the skill is available on the plane; the version is approved and declares
`ctxGroups`; its chain is valid; the arguments match the input schema; the plane binding allows
every effect of the version except `none` (`allowed_effects`, see `skills-factory.md`). Then the
placement rule chooses where the program runs (see "Client executor"). A failed check is a tool
result, not an HTTP error. Error codes include `skill_unavailable`, `version_not_approved`,
`ctx_groups_missing`, `chain_invalid`, `invalid_arguments`, `effect_not_allowed`,
`client_capability_missing`, `runner_unavailable`, `runner_busy`, `timeout`, `skill_blocked`,
`client_result_invalid`, `client_protocol`, `skill_violation_reported`, `skill_call_expired`,
`skill_call_interrupted` and `plane_round_limit`.

Execution:

- The controller runs plane tool calls between model calls in the same request (`default` stream
  and non-stream, `public-v1`). The model never sees `naim_ctx` or `naim_skill_exec`; the client
  never gets `skill_read` or `skill_run` to answer.
- `public-v1`: the plane prompt tells the model to answer only through tool calls and to end with
  `finish_response` after the skill results. A call that must come next (a retry of a final
  answer or of a part, a required action explanation) is forced with `tool_choice: "required"`
  and a tool list of only that tool, never with a named `tool_choice` (llama.cpp accepts only a
  string). A `finish_response.result` is `{}` when the request has no
  `application_result_schema`, whatever the model writes there. A `finish_response` that breaks
  its schema is retried as a final answer (at most 2 retries); a schema fault of an application
  tool update, an `append_response`, a progress report or the text limit fails as before.
- A request has at most 8 plane rounds. After them the model gets no plane tools, and a further
  plane call returns `{"error":"plane_round_limit"}`. A model that still calls plane tools ends the
  request with `stop_reason: plane_round_limit`. Token and time budgets are shared with the request.
- `ctx.knowledge.search` and `ctx.knowledge.read` use the plane Knowledge Vault with the knowledge
  scope that the call started with: the owner, `knowledge_scope_id` and the selected knowledge of
  the plane, with the rules of the interaction knowledge context. `knowledge.read` returns a block
  that the plane owns or selects, in the scope of the call owner and not expired (the rule of the
  Knowledge Vault search). A resumed call keeps this scope. `ctx.http.get` uses the plane
  WebGateway fetch when browsing is enabled, bounded by the rest of the call time.
- `ctx.knowledge.put/get/delete` keep the data of a skill (see "Skill data").
- The controller sends a busy runner (`503 busy`) the run again with a short backoff while the call
  has time left; `runner_busy` comes only at the time limit. `limits.timeout_ms` bounds the whole
  call, also across client answers.
- A run that breaks the program contract blocks the called version only for the model that ran it,
  with the reason `executor: <violation>`; the tool result is `{"error":"skill_blocked"}`. Other
  models can use the version until the operator revokes it. A blocked version that the model
  selects gives the same error. A chain version that the program names as the source is only a
  hint from untrusted code: it is added to the reason and gets no block (see `skills-factory.md`).

### Skill creation

The plane setting `skills.programs.model_authoring.enabled` (default `true`, see `skills-factory.md`)
lets the model create program skills. With `skills.programs.enabled=true` and this switch on, the
model gets these plane tools in each response, also without available program skills, and the
rules of skill creation in the system prompt:

- `skill_read {"skillId","includePackage"?}`: with `includePackage: true` the card also has
  `entrypoint`, `outputSchema`, `limits`, `extends` and `files: [{"path","content"}]` (text; a file
  that is not UTF-8 has `contentBase64`) of the current version, so that the model can write a child.
- `skill_draft {"skillId"?,"name","groupPath"?,"usage","extends"?:{"skillId","version"?},
  "entrypoint","inputSchema","outputSchema","effects","ctxGroups","limits"?,
  "files":[{"path","content"}]}` makes a draft version and reviews it (see below). The rules in
  the prompt (the same package rules in a response and in a job) list the fields, the usage
  headings, the `module:Class` entrypoint, the class attribute `skill_id = "<skillId>"`, the `ctx`
  API, the test import path and one complete example draft.
- `skill_revoke {"skillId","version","reason"}` blocks an approved version of a skill that a model
  created in this plane, only for the model that calls it. The reason is `model: <reason>`.
  Result: `{"status":"blocked","skillId","version"}`.
- `skill_create_background {"task","skillId","extends"?}` starts a background job and returns at
  once `{"jobId","status":"queued","skillId"}`. `skillId` is required (a new id or a skill that a
  model of this plane created), so that the answer can tell the user the id. Each draft of the
  job uses this id, also a draft with another `skillId` or without one. The model answers the
  user without waiting; a later answer in the same conversation gets the result (see
  "Notice"). A request without a conversation (`store=false` without `conversation_key`) gets
  a tool description that says that no later answer gets the result.

A response whose answer budget (`max_total_completion_tokens` of its completion policy) is smaller
than `skills.programs.model_authoring.max_call_tokens` (default 8192) cannot hold a package: it gets
only `skill_create_background` and `skill_revoke` and shorter rules, as a managed turn gets only
`skill_create_background`. A `skill_draft` call there returns `{"error":"authoring_disabled"}`.

With the switch off, the model gets none of these tools and uses only the approved skills of the
plane. The controller reads the stored desired state again at each call of `skill_draft`,
`skill_revoke` and `skill_create_background`; when the switch is off now, the call result is
`{"error":"authoring_disabled"}`.

`skill_draft`:

- No `skillId`: the controller makes a program skill id from `name` (a draft with the same name in
  the same creation changes the same skill). Cyrillic letters become Latin letters
  (`Сводка новостей` → `svodka-novostey`); a name without Latin or Cyrillic letters gets
  `skill-<first 8 hex of the SHA-256 of the name>`. A `skillId` that does not exist makes a new skill with
  this id. The tests import the skill as `skills.<skillId with _ for ->.<module>`, so the rules tell
  the model to choose `skillId`. When the id from `name` is taken, the controller does not choose
  another id, because the code of the draft names its id: the result is `{"error":"skill_id_taken",
  "message","freeSkillId"}` with the free id and its import path, and the call costs no draft. A
  skill of that id that a model of this plane created and never approved (no approved or revoked
  version) gets the new draft.
- A new skill has the group `model/<plane>`. The version author is `{"createdIn":"reply" or
  "background","plane","model","session","owner","jobId"?}`; `groupPath` is ignored.
- An existing `skillId` must name a skill that a model created in this plane (the author of its
  first version), that no other plane has attached, and that no skill extends unless a model
  created that skill in this plane too; else `{"error":"not_allowed"}`. A new current version
  would otherwise reach other planes and the child skills of the operator. The model cannot change
  operator skills, built-in skills or the skills of another plane. `skill_revoke` needs only a
  skill that a model created in this plane, because it has no effect on other models.
- `extends` names a program skill of the plane (an available skill or a skill that this creation
  approved); the default parent version is its current version.
- The controller checks the input with the version input rules, then creates the version in
  SkillsFactory and approves it (static checks and tests in the skill runner). Passed: the version
  is approved and current. At the first approval of the skill, the skill is attached to the plane
  and a new binding gets `allowed_effects` = the skill effects that
  `skills.programs.model_authoring.allowed_effects` contains; later versions keep the attachment
  and the binding that the operator set. A skill with other effects cannot run until the operator
  allows them in the binding. Failed: the version is `rejected` with its problems. Without passing
  checks and tests a version is never approved.
- A creation is one request or one background job. It has at most 5 drafts of one skill; the sixth
  call returns `{"error":"authoring_attempts_exhausted","attemptsLeft":0}`. A response has at most
  10 drafts in all, a background job 5. A runner fault (`503`)
  returns `{"error":"runner_unavailable"}` and does not count.
- Result: `{"status":"approved"|"rejected","skillId","name","version","attempt","attemptsLeft",
  "problems":[{"check","path","line","message"}],"tests":{"total","failed","report","violation",
  "error"},"runnable","missingEffects":[...]}` (`attachError` when the attach failed).
  `tests.violation` says why the package did not load, for example a wrong `skill_id`. An approved skill is in the
  `skill_run` enum of the next model call of the same response.
- Progress: `{"phase":"skill_authoring","skillId","version","stage","attempt"}` with the stages
  `checks`, `tests`, `approved` or `rejected` (`default` stream `progress` events; `public-v1`
  `response.progress`).
- Other errors: `invalid_arguments`, `authoring_unavailable` (no SkillsFactory route),
  `authoring_stopped` (a cancelled or timed-out job).

Background jobs (controller table `skill_authoring_jobs`, deleted with the plane):

- A job belongs to the plane, the owner of the request and its conversation: the stored session,
  or `key:<conversation_key>` for `store=false` (empty without a key). An anonymous request gets `owner_required`. Limits: 2 open (`queued` or
  `running`) jobs per owner and plane, 20 per plane; else `job_limit`.
- A worker in the controller process (`NAIM_SKILL_AUTHORING_WORKERS`, 0 to 8, default 1) runs
  queued jobs. A job runs a model loop through the default protocol executor of the plane (the
  plane interaction runtime and the dispatch permit of a non-stream request), with the rules of
  skill creation, the `naim_skill` API, the library list and the skill index as the system prompt,
  the task as the user message, only `skill_read` and `skill_draft`, and at most 24 plane rounds and
  10 minutes. Each model call has `skills.programs.model_authoring.max_call_tokens` completion
  tokens (at most the segment of a named profile); the answer budget of the plane does not stop
  the plane rounds of a job, and the job time limit bounds them. It stops at the first approved draft or after 5 drafts. Each model call waits for
  dispatch at most the dispatch timeout of the plane and never past the job time limit. The time
  limit, a cancel and a controller stop end the job at once, also in a dispatch wait or a model
  call (the job checks its status at most once per second and then updates its row).
- Status: `queued`, `running`, then `approved` (an approved draft), `rejected` (5 failed drafts, or
  the model stopped after failed drafts), `failed` (`time_limit`, `job_failed` for a fault of the
  model loop or the skill runner, `no_draft`) or `cancelled`. A failed job with drafts keeps the
  last draft result in `lastDraft`. A job without an approved draft keeps `modelEnd`:
  `{"text","stopReason","finishReason","completionTokens"}` with the first 1000 bytes of the last
  model text. A controller stop before a decision leaves the job `running`;
  at start and at each worker poll, a `running` job whose row did not change for the time limit
  and 60 seconds becomes `failed` with `{"error":"interrupted"}`. So two controller processes can
  use one database.
- Notice: the next response of the same owner and conversation (a request without a
  conversation gets no notices, so an office agent request of the same owner does not take
  them; `default`: `naim.skill_authoring` in the
  non-stream body and in the stream `complete` and `session_complete` events; `public-v1`:
  `skill_authoring` in the response object) has `[{"jobId","status","skillId","version","name",
  "runnable","problems"?}]` for each finished job that no response reported (at most 20). The job
  is marked notified only after such a response was built (non-stream) or its terminal event was
  sent (stream); a request that fails before keeps the notices for the next response. The model
  gets one system line for each such job: `Background skill creation finished: "<name>" (<skillId>
  v<n>) approved`; the name has no control characters and at most 80 bytes.
- A draft that was approved before a cancel took effect stays approved; the cancelled job keeps
  its result (`skillId`, `version`).

Job API (plane credential, like the chat request):

- `GET /api/v1/planes/<plane>/skill-authoring/jobs?limit=` (1 to 100, default 20): the jobs of the
  caller; an administrator (web session) gets all jobs of the plane.
- `GET /api/v1/planes/<plane>/skill-authoring/jobs/<id>`: `{"jobId","plane","status","task",
  "skillId","extends","attempts","result","notified","createdAt","updatedAt"}`. `attempts` is the
  number of drafts that became versions.
- `POST /api/v1/planes/<plane>/skill-authoring/jobs/<id>/cancel`: cancels a queued or running job
  (`409 job_finished` for a finished job).
- The owner sees only its jobs (`404 job_not_found` for others). An anonymous caller gets
  `403 owner_required`.

### Skill data

A program keeps JSON values by key in the plane Knowledge Vault. The controller does these
operations (group `knowledge`; the run suspends like for `knowledge.search`):

| Operation | Effect | Arguments | Value |
|---|---|---|---|
| `knowledge.put` | `write` | `key`, `value` (any JSON), `title`?, `expiresInSeconds`?, `expectedVersionId`? | `{"blockId","versionId","created"}` |
| `knowledge.get` | `read` | `key` | `{"blockId","versionId","value","title","updatedAt"}`, or `null` when the key is absent or expired |
| `knowledge.delete` | `write` | `key` | `{"deleted": bool}` |

- The plane binding must allow the effect (`allowed_effects`); the version declares it.
- Namespace: the plane, the request owner and the root skill of the called chain (the first skill
  of the `extends` chain). All versions and child skills of one root share the keys; another root
  skill cannot write them. The owner key is `user:<id>`, `service_account:<id>`,
  `secured_connection:<hash>` or the `external_subject:...` owner. An anonymous request gets
  `owner_required`. A secured connection can read but not write (`owner_required`), because its
  key changes with each session. A resumed call keeps the owner of the call.
- Identity: the controller secret `knowledge_owner_secret` (controller setting, made on first use;
  never in desired state, assignments, runtimes or responses) keys HMAC-SHA256 values, so nobody
  outside the controller can compute them. The block id is also the knowledge id; the program
  never chooses it:

  ```text
  skill-data-<HMAC(plane)[:16]>-<HMAC(plane, owner key)[:32]>-<HMAC(root)[:16]>-<HMAC(key)[:32]>
  ```

  The protected scope of the owner is the subject scope of an external subject, else
  `owner:<HMAC("owner", plane, owner key)>` (64 hex). The chat knowledge context uses the same
  scope.
- Block: type `skill_data`, title `title` or the key, body the value (a string as is, else compact
  JSON), `created_by` `skill:<skillId>@<version>`, payload `{value, key, rootSkillId, skillId,
  version, operation: {id, created}, expires_at_epoch_ms?}`, and the protected scope of the owner.
- Visibility: only the same owner in the same plane sees the data, in `knowledge.search`,
  `knowledge.read` and in the knowledge context of its chat requests (the controller adds the field
  `owner_scope`; a company-scoped request of the owner also sees it). Other owners and anonymous
  requests do not see it. Subject client sync never exports or changes `skill_data` blocks.
- Limits: `key` 1 to 128 bytes without control characters, `value` at most 64 KiB of JSON, `title`
  1 to 200 characters, `expiresInSeconds` 60 to 31536000, at most 1000 live keys per namespace
  (the controller table `skill_data_keys`; a store transaction counts and adds a key, so two
  controller connections cannot pass the limit). A new key over the limit gets `quota_exceeded`; an
  update of a key is always allowed. An expired key is absent; the next `put` of the namespace
  purges expired keys.
- Deletes remove the value: `knowledge.delete`, the expiry cleanup and the plane delete use the
  purge routes (`/v1/blocks/purge-batch`, `/v1/blocks/purge-prefix` with the plane part of the
  id), not a deletion record. `knowledge.delete` returns `deleted: true` when a block existed.
  When the controller deletes a plane, it purges the skill data of the plane (a vault failure is
  logged) and the table rows go with the plane.
- Versions: `expectedVersionId` writes only when the key has this version (`""`: only when the key
  is absent), else `version_conflict`. Without it, the version comes from the title and the value:
  the same value gives the same version.
- Replay: each put stores its operation id (`<skill call id>:<seq>`). A put of an operation whose
  block is already current returns the stored result (`versionId` and `created` of the first run)
  and writes nothing, also when `expectedVersionId` or the expiry would now differ. `created` is
  true when the key had no live value before the operation.
- A write with an unknown outcome (no answer, a server error) keeps the quota place of a new key:
  `get` returns `null` and `delete` frees it. A refused write (4xx) of a key without an earlier row
  gives the place back.
- Task errors: `owner_required`, `invalid_key`, `invalid_arguments`, `value_too_large`,
  `quota_exceeded`, `version_conflict`, `effect_not_allowed`, `knowledge_unavailable` (also for a
  failed transport) and `not_supported` (the plane has no Knowledge Vault). Receipt:
  `{"op","blockId","versionId"?,"bytes","at"}`.

### Knowledge Vault scopes

A block scope with the prefix `external_subject:` or `owner:` is protected: it holds the private
data of one owner (subject memory, skill data).

- Runtime: a protected scope counts only when the controller admits it in the header
  `x-naim-knowledge-protected-scopes` (a JSON array). The controller sets this header only from typed
  parameters on paths that checked the owner: the subject memory route, the plane tools and the chat
  knowledge context. Public request headers never reach the runtime. A read request keeps only
  admitted protected scopes in `scope_ids`, `scope_id` and `owner_scope`. `GET /v1/blocks/<id>`,
  `GET /v1/heads/<knowledge id>` and `GET /v1/blocks/<id>/neighbors` answer as not found for a
  block with a protected scope that is not admitted. Search, context, graph, catalog, query route,
  markdown export and the operator client sync export omit such blocks (also as redacted ids).
- Search: a protected block is visible only to a request that names its scope (`scope_ids` /
  `scope_id`, or `owner_scope` for an `owner:` scope). A block whose scopes are all protected is
  decided by this owner match alone; the company scope filter applies to the other blocks. Such a
  block is indexed only under its scopes, not in the plane-wide retrieval index, and the owner scope
  has its own candidate budget (32 per term), so owner data does not take the candidates of the
  plane knowledge.
- Controller routes `/api/v1/knowledge-vault/*` and `/api/v1/planes/<plane>/knowledge-vault/*`
  (also the MCP `knowledge.*` operations, which use them): for a caller that is not an
  administrator (a service account too), the controller removes `owner_scope` from the body and
  refuses with 403 `protected_knowledge` a protected value in `scope_ids` / `scope_id`, a path
  `blocks/<id>` or `heads/<id>` with an id that starts with `skill-data-` or `subject-memory-`,
  such an id in the body (`block_id`, `knowledge_id`, `from_block_id`, `to_block_id`, `center_id`,
  `block_ids`, `knowledge_ids`, `center_ids`) and a `block_id_prefix` that can select such ids.
  An administrator keeps the raw routes, but the runtime still shows private blocks only for
  admitted scopes; the owner routes are the only read path of private data.
- Rights on `/api/v1/planes/<plane>/knowledge-vault/*`: a session of a user who is not an
  administrator (web, SSH, secured SSH, MCP) can read, and can use `search`, `context`,
  `query-route`, `graph-activity`, `graph-overview`, `graph-neighborhood`, `client-sync/export` and
  `client-sync/push`. Other requests give 403. An access key needs the scope of the operation.
- `client-sync/export` on the path of a plane, for each caller that is not an administrator
  session: the records of the plane, its `selected_knowledge_ids` and the records without a plane.
  The cursors are opaque and are valid for one plane.
- `client-sync/push` on the path of a plane, for each caller that is not an administrator session:
  the plane changes its records and the records without a plane. Its selected records of other
  planes are read only, and private owner data is closed. The plane changes a relation if it can
  change the block `from_block_id` and can read the block `to_block_id`. A block that does not exist
  refuses nothing. A delete of a block deletes its relations, so a block without a plane stays if it
  has a relation that the plane cannot change, and each block stays if it has a private relation. A
  stored record keeps its owner plane, and a new record can have only the plane of the path or no
  plane. A refused write is an item of `conflicts` with the reason `write_refused` and without
  `remote_payload`. The other writes of the batch are processed. The knowledge runtime applies the
  limit: an earlier runtime ignores it.
- `client-sync/push` without an account gives a result for each write that it can read: an item of
  `accepted_outbox_ids` is stored, an item of `conflicts` is not. The reasons for a write that the
  store cannot do are `invalid_block`, `knowledge_changed`, `version_conflict`, `invalid_relation`,
  `relation_exists` and `invalid_write`. The same relation sent again is accepted. With an account,
  a block or a relation that is not valid gives 400, and the batch stores nothing. A block that
  moves to another knowledge object is a conflict there too.
- The same limit applies for an access key on the path of a plane to `DELETE` of `blocks`,
  `relations` and `sources`, `POST relations`, `blocks/purge-prefix`, and the proposals: `overlays`,
  `markdown-import`, `replica-merges` and `PUT reviews/<id>`. A refused delete, relation or review
  decision gives 403 `write_refused` without data of the stored record, also for a record with a
  wrong type. `purge-prefix` keeps the closed blocks and does not count them. Its cursor is opaque.
- A merge writes nothing of a proposal with a closed record. Such a proposal gets a review item of
  the type `plane_limit`. A stored proposal of an access key keeps the limit in each merge.
  An access key decides only the review items of its plane, and its accept has the limit. An
  administrator accepts each record of a proposal.
- `POST blocks`, `blocks/purge-batch`, `heads`, `log-segments`, `source-ingest`, `capsules` and
  `catalog` do not have this limit: planes that share a vault replace and purge the blocks of each
  other. An earlier runtime ignores each limit and stores a proposal without it.
- `POST blocks`, `blocks/purge-batch` and `PUT heads/<id>` refuse, for each caller that is not an
  administrator session, a change of private owner data: a stored block with a private owner, also
  after its delete, a knowledge object that a subject wrote or whose head is such a block, and the
  ids with the prefixes `skill-data-` and `subject-memory-`. A new block cannot have a private type
  or scope. The answer is 403 `write_refused` without data of the stored record. One such block
  refuses the whole purge batch, and nothing of it is purged. A purge of an open block also removes
  its private relations. An earlier runtime ignores this limit.
- Only the exact form of a Knowledge Vault path is accepted, with and without a plane. Another form
  gives 404.

### Continuation messages

Only an unfinished response has hidden rounds: the client must answer tool calls (`default`:
`finish_reason: tool_calls`, also for `naim_ctx` and `naim_skill_exec`; `public-v1`:
`response.tool_required`). Then the rounds come in `naim.continuation_messages` (`default`,
non-stream response and the stream `complete` and `session_complete` events) or
`continuation_messages` (`public-v1`). They are the plane rounds, `append_response` and
`report_progress` rounds and the `naim_ctx` or `naim_skill_exec` view, and they end
with the assistant message of the calls that the client answers (in `default`, followed by the
results of its plane calls).

Client rule: if the response has `continuation_messages` (`naim.continuation_messages` in
`default`), add them to the history instead of `message`, then add your tool results. A finished
response has no such field: add `message` as before.

With a stored session (`store=true`) the controller stores the same messages for an unfinished
response, and only the final assistant message for a finished one. In `public-v1` an action
explanation counts only after the last user message.

When a model message has plane calls and client calls, the controller runs the plane calls first.
`message.tool_calls` then has only the calls that the client answers.

### Client operations (`naim_ctx`)

A program that runs in the plane can ask for an operation of the groups `files`, `devices` or `ui`.
If the client declared that capability, the controller stores the call and returns a tool call
that replaces the `skill_run` call with the same id:

```json
{"id": "<skill_run call id>", "type": "function",
 "function": {"name": "naim_ctx",
              "arguments": "{\"skillCallId\":\"<32 hex>\",\"seq\":0,\"op\":\"files.read_bytes\",\"args\":{...},\"effect\":\"read\"}"}}
```

`default` ends with `finish_reason: tool_calls`; `public-v1` with `response.tool_required`. The
client does the operation (it approves it itself) and answers in the next request with
`{"role":"tool","tool_call_id":"<same id>","content":"{\"ok\":true,\"value\":...,\"error\":\"\",\"receipt\":{...}}"}`.

- The controller takes the operation and its arguments from the stored call, never from the client.
- A call is bound to the plane, the owner of the request that started it (`owner_kind`, user) and,
  when that request continued a session (`session_id`), to that session. Only a request with the
  same owner (and session) resumes it. An anonymous client without a session is bound only to the
  plane and the call id.
- The `seq` of the answered `naim_ctx` call must be the pending operation of the call:
  `400 naim_ctx_seq_mismatch`. A `naim_ctx` call without a tool result: `400 naim_ctx_result_missing`.
  A call that another request runs: `409 skill_call_running` (retryable). A running call older than
  its time limit and 30 seconds has stopped: it fails with `skill_call_interrupted`.
- The program runs again with the longer journal. If it needs the client again, the response is a
  new `naim_ctx` call (next `seq`) and the model is not called.
- Before each model call the controller rewrites the history: the first `naim_ctx` call of a skill
  call becomes its `skill_run` call with the final result; later `naim_ctx` pairs of the same call
  are removed. A pair of an unknown, expired or foreign call stays as a `skill_run` call
  (`{"skillCallId"}` as arguments) with the result `{"error":"skill_call_expired"}`; a missing
  result is added.
- An open call (waiting for the client) is stored 24 hours after its last change. A completed or
  failed call keeps its arguments and result (not its journal) 30 days.
- Without the capability the call fails with `client_capability_missing`; the version is not
  revoked.

### Client executor (`naim_skill_exec`)

Code goes to the data. The controller chooses the place of each `skill_run` call after the checks
of "Plane Tools":

1. `D` = the `ctxGroups` of the version ∩ {`files`, `devices`, `ui`}.
2. `D` empty: the plane skill runner runs the program.
3. A group of `D` that is not in `naim_ctx.capabilities`: `client_capability_missing`.
4. `naim_ctx.executor` matches: `runtime` = `python-<runtime.python of the version>`, `libs` =
   `runtime.libraries` of the version, and the package blobs of the chain are at most
   `maxPackageBytes`: the device runs the program.
5. Else the plane skill runner runs it, with `naim_ctx` for the device operations.

A skill with device and plane groups goes to the device when rule 4 holds. The call stores
`placement` (`plane` or `device`); the receipt has it.

Hand-off. The controller replaces the `skill_run` call (same id) with:

```json
{"id": "<skill_run call id>", "type": "function",
 "function": {"name": "naim_skill_exec", "arguments": "<JSON text of:>"}}
{"skillCallId": "<32 hex>", "skillId": "pdf-word-count", "version": 2, "packageSha256": "<hex>",
 "chain": [{"skillId": "pdf-text", "version": 1, "entrypoint": "skill:PdfTextSkill",
            "effects": ["read"], "ctxGroups": ["files"], "packageSha256": "<hex>",
            "packageBytes": 5120}, {"skillId": "pdf-word-count", "...": "same keys"}],
 "arguments": {}, "inputSchema": {}, "outputSchema": {},
 "limits": {"timeout_ms": 30000, "memory_mb": 512, "output_kb": 256, "ctx_calls": 50},
 "runtime": "python-3.13", "libs": "naim-skill-libs-2026.11", "expiresAt": "<UTC ISO 8601>"}
```

`chain` lists the versions from the root skill to the called skill. `default` ends with
`finish_reason: tool_calls`, `public-v1` with `response.tool_required`; the hidden rounds are in
the continuation messages. The client answers in the next request with
`{"role":"tool","tool_call_id":"<same id>","content":"<JSON text of:>"}`:

```json
{"status": "completed",
 "result": {"status": "ok", "data": {}, "message": "", "evidence": []},
 "error": "", "violation": "", "violationSource": null, "durationMs": 640,
 "journal": [{"seq": 0, "op": "files.read_bytes", "group": "files", "argsSha256": "<hex>",
              "ok": true, "error": "", "valueBytes": 812345, "valueSha256": "<hex>",
              "receipt": {}}],
 "executor": {"os": "macos", "sandbox": "seatbelt", "python": "3.13.15",
              "libs": "naim-skill-libs-2026.11"}}
```

`argsSha256` is the SHA-256 of the canonical JSON of the operation arguments (sorted keys, no
spaces, UTF-8). The journal has hashes, not values: file data stays on the device. The controller
checks the answer of an open device call of the same owner and session (else the history gets
`skill_call_expired`, as for `naim_ctx`):

- `status`: `completed`, `failed` or `unavailable`; another value or shape: `client_result_invalid`.
- `executor` is `{os, sandbox, python, libs}`, each a text of at most 64 bytes; else
  `client_protocol`.
- `completed`: `result` is `{status: ok|error|needs_input, data: {}, message, evidence?}`, at
  most `limits.output_kb`, and the `data` of an `ok` result matches `outputSchema`; else
  `client_result_invalid`.
- The journal has the seqs 0..n-1 with n ≤ `limits.ctx_calls`, each `{seq, op, argsSha256,
  receipt?}` (receipt object of at most 4 KiB), and every operation that the ctx route served has
  the same `seq`, `op` and `argsSha256`. An entry that the ctx route did not serve must be an
  operation of a device group that the version declares (`files`, `devices`, `ui`) or of `clock`
  or `random`; a `knowledge` or `http` entry must come from the ctx route. Else
  `client_protocol`.
- `failed` with a `violation`: `skill_violation_reported`; the report is logged and the version
  gets no block (the client is not trusted). Without a violation the error code is the
  part of `error` before `:` when it is one of `static_check`, `timeout`, `memory_limit`,
  `output_limit`, `message_limit`, `ctx_call_limit`, `journal_limit`, `invalid_arguments`,
  `program_exit`, `executor_error` or `user_denied`, else `client_failed`; the message has at
  most 500 bytes.
- `unavailable` (the sandbox does not work, a package fetch failed): the plane runs the call once
  with `naim_ctx`, from an empty journal; the call stays in the plane. After the ctx route served
  an operation of the call, `unavailable` is `client_protocol`: a rerun would repeat the effects.
- These client faults never block or revoke a version. A violation in the plane runner has its
  own rule (see "Execution").
- A success is the normal `skill_run` result; the receipt has `placement: "device"`, `executor`,
  `durationMs` (from the client, bounded by `timeout_ms`) and `ctxReceipts`: the receipt of each
  served operation, and each other client receipt with `"origin":"client"`.
- The call stores `placement` and `client_journal_json`. An open device call expires 24 hours
  after its start (ctx operations do not extend it), a finished call 30 days after it finished. The history rewrite makes the pair the
  `skill_run` call with the final result.

Routes of a device call (the chat credential, `AuthenticatePlaneRequest`). The call must be open,
`placement=device`, and belong to the plane and the owner of the caller; a call of a continued
session needs `?session_id=<session>`. Else `404`.

- `GET /api/v1/planes/<plane>/interaction/skill-calls/<id>/packages/<sha256>`: the canonical
  package blob `{"files":[{"path","contentBase64"}]}` of a version in the chain of the call
  (`404 package_not_found` for another hash). The client checks `sha256(body)` and safe relative
  paths.
- `POST /api/v1/planes/<plane>/interaction/skill-calls/<id>/ctx` `{"seq","op","args"}` →
  `200 {"ok","value","error","receipt"}`: one operation of the groups `knowledge` and `http` that
  the controller does with the backends of the plane (scope of the call, operation id
  `<id>:<seq>`, at most 30 s). The group must be in `ctxGroups` and the effect in the binding
  effects of the version; else `403 effect_not_allowed`. A stored `seq` with the same `op` and
  `args` answers its stored entry again (no second effect); other arguments:
  `409 ctx_seq_conflict`. At most `limits.ctx_calls` operations (`409 ctx_call_limit`); an
  operation that runs at the same time: `409 skill_call_running`. The served entries of a call
  have at most 32 MiB (the runner journal limit); an operation above it ends the call with
  `409 journal_limit`. Task errors are `ok:false`. Each write of a call compares the revision of
  the loaded copy, so two requests never both write the journal.

Skill run without a model turn: `POST /api/v1/planes/<plane>/interaction/skill-runs` (same
credential) with `{"skillId","version"?,"arguments":{},"naim_ctx"?}` runs one `skill_run` call
through the same plane tools loop and placement rule. The answer is
`{"status":"completed","result":<skill_run result>}` or
`{"status":"tool_required","message":<assistant message with a naim_ctx or naim_skill_exec call>}`.
The client answers with `{"messages":[<that message>, {"role":"tool","tool_call_id","content"}],
"naim_ctx"?}` and gets the next answer of the same form. A wrong body gives
`400 invalid_request`; a plane without available program skills gives `404 skill_unavailable`.
