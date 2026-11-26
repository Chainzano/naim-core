# SkillsFactory

## Summary

`SkillsFactory` is the controller-owned canonical catalog of Skills in `naim-node`.

- A skill is a permanent record: `id`, `name`, `group_path`, `internal`, `current_version` and
  `blocked_reason`. Its content is in its versions.
- A version is immutable after creation. Only its review fields change. A version has one kind:
  - `instructions`: usage text that the plane adds to the system prompt.
  - `program`: usage text and a Python package that the skill runner executes (program skills).
- The first version sets the kind of the skill. Later versions keep that kind.
- The canonical store is RocksDB at `<controller.sqlite>.skills.rocksdb` (format 2): skill records,
  versions and content-addressed package blobs. SQLite keeps only the skill ID index for the
  foreign keys of `plane_skill_bindings`.
- Plane selection uses `desired-state.v2.skills.factory_skill_ids[]`. A plane uses the current
  version of each attached skill.
- Plane-local binding metadata stays plane-scoped: `enabled`, `session_ids[]`, `naim_links[]`.

Design: naim-docs `NAIM/Architecture/Program Skills.md`.

## Controller APIs

Global catalog:

- `GET /api/v1/skills-factory`: skill summaries and groups
- `POST /api/v1/skills-factory`: create a skill `{id?, name, group_path?, internal?}`
- `GET /api/v1/skills-factory/<skill_id>`: summary, plane names and version history
- `PATCH /api/v1/skills-factory/<skill_id>`: `{name?, group_path?, internal?}`
- `DELETE /api/v1/skills-factory/<skill_id>`: 409 while a version of another skill extends it
- `POST /api/v1/skills-factory/<skill_id>/versions`: create a draft version
- `GET /api/v1/skills-factory/<skill_id>/versions/<version>`: version JSON
- `GET /api/v1/skills-factory/<skill_id>/versions/<version>/package`: package files
- `POST /api/v1/skills-factory/<skill_id>/versions/<version>/approve`
- `POST /api/v1/skills-factory/<skill_id>/versions/<version>/revoke`: `{reason}`
- `POST /api/v1/skills-factory/groups`, `.../groups/rename`, `.../groups/delete`

Errors: 400 invalid input, 404 not found, 409 conflict, 503 skill runner not available.

Plane-scoped catalog:

- `GET /api/v1/planes/<plane>/skills`: attached skills with the binding fields, `current` (the
  current version JSON) and `chain` (the ancestor versions of program skills)
- `POST /api/v1/planes/<plane>/skills/<skill_id>/attach`
- `PATCH /api/v1/planes/<plane>/skills/<skill_id>`: `{enabled?, session_ids?, naim_links?}`
- `DELETE /api/v1/planes/<plane>/skills/<skill_id>`: detach only
- `GET /api/v1/planes/<plane>/skills/packages/<sha256>`: a package blob of an attached skill or its
  chain, for the plane skills runtime
- `POST /api/v1/planes/<plane>/skills/resolve-context`: lexical selection debug

Skill content cannot be created or changed through the plane API.

Model Library:

- `GET /api/v1/model-library`: each model item includes `skills_factory_worker`
- `POST /api/v1/model-library/skills-factory-worker`: body `{ "path": "<absolute-model-path>" }`

## Version input

Instructions version:

```json
{"kind": "instructions", "usage": "...", "matchTerms": ["..."], "author": {"createdIn": "operator"}}
```

Program version:

```json
{"kind": "program", "usage": "## Когда применять ...", "extends": {"skillId": "table-read", "version": 2},
 "entrypoint": "skill:CsvReportSkill", "inputSchema": {"type": "object"},
 "outputSchema": {"type": "object"}, "effects": ["read"],
 "limits": {"timeout_ms": 30000, "memory_mb": 512, "output_kb": 256, "ctx_calls": 50},
 "package": {"files": [{"path": "skill.py", "contentBase64": "..."}]},
 "author": {"model": "...", "session": "...", "createdIn": "background"}}
```

Rules (one copy: `controller/src/skills/skill_version_input.cpp`):

- Program usage has the sections "Когда применять / When to use", "Аргументы / Arguments",
  "Результат / Result" and "Ограничения / Limits", at most 4 KB. Instructions usage: 64 KB.
- A program skill ID uses `a-z`, `0-9` and `-`, starts with a letter, at most 64 characters.
- The runtime is fixed: Python 3.13 and `naim-skill-libs-2026.11`.
- `effects` is a subset of `none`, `read`, `write`, `network`, `device`.
- Limits are within the plane maxima; the defaults are the maxima.
- The package has 1 to 200 files, at most 1 MB, safe relative paths and the entrypoint module.
- `extends` names an approved program version; the chain has at most 4 levels and no cycle; the
  child declares all effects of its parent.
- `author.createdIn` is `session`, `reply`, `background` or `operator`. The controller writes
  `cascade`, `seed` and `migration` versions itself.

## Review and revocation

- Approve of an instructions draft: the version is approved and becomes current.
- Approve of a program draft: the controller sends the chain with its packages to the skill
  runner (`runtime/skill-runner`, `/v1/check` with the schemas, then `/v1/test`). Passed: approved
  and current. Failed: rejected with the problems or the test report. A runner fault keeps the
  draft (503).
- The skill runner address and token come from `NAIM_SKILL_RUNNER_URL` and
  `NAIM_SKILL_RUNNER_TOKEN` of the controller process.
- Revoke: the version becomes `revoked`; the skill goes back to its last other approved version,
  or has no current version.
- Child skills (cascade): when the current version of a parent changes, each child whose current
  version extends the old parent version gets an automatic `cascade` version with the new parent,
  and this version is reviewed. Passed: the child moves. Failed: the child stays on its version;
  after a revocation it is blocked (`blocked_reason`).
- After an approval or a revocation, the controller asks the skills runtime of each running plane
  with skills to sync.

## Built-in skills

The controller seeds `code-agent-*`, `knowledge-vault-replica-*` and `naim-mcp` as instructions
skills, once for each database in a controller process. A new approved `seed` version appears only
when the built-in text changes, so an operator version stays current until then.

## Desired State Contract

```json
{"enabled": true, "factory_skill_ids": ["skill-alpha", "skill-beta"]}
```

- `factory_skill_ids[]` is valid only when `skills.enabled=true`
- items must be unique non-empty strings
- `Skills` remains `llm`-only

## Behavior

### Factory delete

Deleting a skill from `SkillsFactory` is a global detach: the record, its versions, its unused
package blobs, its plane bindings and its id in every `factory_skill_ids[]` are removed.

### Runtime synchronization

Each `skills-<plane>` runtime owns a local SQLite replica of the attached skills: the skill and
binding fields, the current version, the ancestor versions and the package blobs. The runtime
pulls the plane catalog at startup, every hour, and on `POST /v1/sync`. It fetches missing package
blobs and checks their sha256. The replica changes only through sync; the runtime has no write
API. Interaction-time resolution reads only this replica.

### Interaction-time activation

- Only the current version of an `instructions` skill without `blocked_reason` is added to the
  system prompt: `Skill: <name>`, `Instructions:` and the usage text.
- Program skills are never added to the prompt (the plane tool `skill_run` comes in a later
  stage). An explicit `skill_ids[]` item that names a program skill is skipped without an error.
- If `skill_ids[]` is present and non-empty, explicit selection takes precedence.
- Otherwise `auto_skills` defaults to `true`, and the plane selects a bounded set of instructions
  skills lexically by name, usage and `match_terms`. This selection stays until the skill index
  replaces it.

### Common Knowledge Vault Skills

`naim-node` seeds three built-in, ungrouped instructions skills for read-only Knowledge Vault
replica work: `knowledge-vault-replica-search`, `knowledge-vault-replica-answer-with-citations`
and `knowledge-vault-replica-gap-check`. When an LLM plane has both `skills.enabled=true` and
`knowledge.enabled=true`, controller desired-state preparation appends these ids to
`skills.factory_skill_ids[]` if they are missing.

### Maglev Workflow Skills

Maglev desired states attach their own skills explicitly. They are not auto-attached to every LLM
plane.

## Operator UI

- Skills page: catalog by group with kind, current version, review status and blocked reason;
  skill detail with the version history; version detail with usage, schemas, effects, limits,
  package files, tests, review checks and problems; approve and revoke actions; creation of skills
  and instructions versions. Program versions are read only.
- Plane editor: `Skills Factory` selector under `Features`; selected records persist into
  `desired-state.v2.skills.factory_skill_ids[]`.
- Plane skills panel: attach, edit the binding, enable, disable and detach.
- Plane dashboard: `enabled`, `enabled_count` and `total_count` of the plane-local attached skills.
- Models page: one `Skills Factory Worker` designation (no runtime behavior yet).
