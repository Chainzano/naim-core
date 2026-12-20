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
- Plane-local binding metadata stays plane-scoped: `enabled`, `session_ids[]`, `naim_links[]`,
  `allowed_effects[]`.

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
- `PATCH /api/v1/planes/<plane>/skills/<skill_id>`: `{enabled?, session_ids?, naim_links?,
  allowed_effects?}`. `allowed_effects` is a subset of `read`, `write`, `network` and `device`
  (default `["read"]`): the program effects that the plane allows for this skill. A program runs
  through `skill_run` only when every effect of its version except `none` is allowed. The client
  still approves its own file, device and app operations (`naim_ctx`). `write` also lets the
  program keep its data in the plane Knowledge Vault (`ctx.knowledge.put` and `delete`; see "Skill
  data" in `external-inference-contract.md`). The data of a skill belongs to its root skill and to
  the request owner; the controller purges it when it deletes the plane.
- `DELETE /api/v1/planes/<plane>/skills/<skill_id>`: detach only
- Attach, `PATCH` and `DELETE` on a plane with skills on change only the attached skill list and
  the bindings. They keep the plane generation (event `skills-updated`), so no change waits for
  a restart, and the plane skills runtime syncs at once. An attach that turns skills on gets a
  new generation, like other desired state changes.
- `GET /api/v1/planes/<plane>/skills/packages/<sha256>`: a package blob of an attached skill or its
  chain, for the plane skills runtime
- `POST /api/v1/planes/<plane>/skills/resolve-context`: lexical selection debug
- `GET /api/v1/planes/<plane>/skills/<skill_id>/egress-grants`: the device grants of the skill
  that the caller stored (`{grants: [{grant_id, package_sha256, egress, issuer_device_id,
  issuer_principal, expires_at_ms, created_at, revoked_at, active}]}`), newest first. The owner of
  a grant is the controller principal of the plane credential that stored it (a user or a service
  account). Another principal does not see the grant and gets 403 on its revoke.
- `POST /api/v1/planes/<plane>/skills/<skill_id>/egress-grants`: `{meshApproval}`, a device-signed
  grant for the declared public reads of the current package (see "Public reads of a program").
  An earlier active grant of the same package is revoked.
- `DELETE /api/v1/planes/<plane>/skills/<skill_id>/egress-grants/<grant_id>`: revokes the grant in
  the controller and in the outbound broker (WebGateway `revoke`). The call is safe to repeat.
- A plane skill item has `egress_grant`: the active grant of the current package
  (`{grant_id, expires_at_ms, issuer_device_id, issuer_principal}`) or `null`. Maglev shows and
  revokes only the grants that the principal of the device signed.

Errors of the plane-scoped catalog: 400 invalid input; 404 `not_found` for a plane, skill or
package that does not exist and for a skill that is not attached to the plane (GET, PATCH and
DELETE of `/skills/<skill_id>`, packages); 409 `conflict` for a real conflict, for example a plane
without enabled skills, a plane that is not `llm`, or a failed apply of the desired state.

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
 "outputSchema": {"type": "object"}, "effects": ["read"], "ctxGroups": ["files"],
 "limits": {"timeout_ms": 30000, "memory_mb": 512, "output_kb": 256, "ctx_calls": 50},
 "package": {"files": [{"path": "skill.py", "contentBase64": "..."}]},
 "author": {"model": "...", "session": "...", "createdIn": "background"}}
```

Rules (one copy: `control/src/skills/skill_version_input.cpp`):

- Program usage has the Markdown heading lines `## When to use`, `## Arguments`, `## Result` and
  `## Limits` (or `## Когда применять`, `## Аргументы`, `## Результат`, `## Ограничения`), at most
  4 KB. Instructions usage: 64 KB.
- A program skill ID uses `a-z`, `0-9` and `-`, starts with a letter, at most 64 characters.
- The runtime is fixed: Python 3.13 and `naim-skill-libs-2026.11`.
- `effects` is a subset of `none`, `read`, `write`, `network`, `device`.
- `ctxGroups` (required, may be empty) is a subset of `files`, `devices`, `ui`, `knowledge`,
  `http`: the context groups that the code uses (`ctx.now` and `ctx.random` need none). The
  controller places each call by them: `files`, `devices` and `ui` are the data of the client
  device (see "Client executor" in `external-inference-contract.md`). The static check
  `ctx_groups` reports an undeclared `ctx.<group>` use, and the executor refuses such an
  operation with the violation `undeclared_group: <op>`. A version stored before the field has no
  `ctxGroups` and is not admitted to `skill_run` (`ctx_groups_missing`); make a new version. The
  version JSON has `ctxGroups` (`null` for such a version).
- `egress` (program only): the public GET URLs that the code reads with `ctx.http.get`, 1 to 4
  templates `{"method": "GET", "url": "https://<host>/<path>?<query>", "args": {"<name>":
  {"maxChars": 1..200}}}`. It is required with the ctx group `http` and needs the effect
  `network`. The host is exact and lowercase; there is no port, user part or fragment. A place
  `{name}` fills one whole path part or one whole query value, and each arg names exactly one
  place. The version JSON has `egress` (`[]` without it). In the review tests,
  `naim_skill.testing` answers only URLs that match a template (`egress_not_declared`).
- Limits are within the plane maxima; the defaults are the maxima.
- The package has 1 to 200 files, at most 1 MB, safe relative paths and the entrypoint module.
- `extends` names an approved program version; the chain has at most 4 levels and no cycle; the
  child declares all effects and all ctx groups of its parent.
- `author.createdIn` is `session`, `reply`, `background` or `operator`. The controller writes
  `cascade`, `seed` and `migration` versions itself. `author` can also have `plane`, `owner` and
  `jobId` (at most 256 bytes each): the controller writes them for a version that a model created
  (see "Skill creation by the model").

### Public reads of a program

A program reads public pages only through the WebGateway and the outbound broker, and only with a
device grant for the exact package:

1. The owner approves the declared `egress` once, on an enrolled device. The device signs a data
   release (`maglev.mesh.capability.v1`, `approval.type` `native_tool`) with one operation
   `{kind: "skill.egress_grant", skillId, packageSha256, egress, expiresAtEpochMs, ratePerHour}`.
   The expiry is at most 366 days after the signature; `ratePerHour` is 1 to 240.
2. The client sends the signed envelope to `POST .../egress-grants`. The controller checks that
   the grant names the plane, the skill, the current package and its `egress` exactly, and keeps
   it (table `skill_egress_grants`). The controller does not check the signature.
3. Each `ctx.http.get` of that package sends the active grant (`egress_authorization:
   {skillGrant, skillId, packageSha256}`). Without an active grant the operation fails with
   `egress_grant_required` before the WebGateway.
4. The broker checks the device signature and enrollment, that the issuer allows `public.fetch`,
   the skill and package binding, the expiry, the revocation and the hourly rate. The URL must
   match one signed template exactly: the same scheme, host, path parts and query keys; a value
   has only letters, digits, spaces and `- . , '`, inside its `maxChars`, in its canonical
   encoding. The broker follows no redirect for a grant read and writes an audit row
   (`skill.fetch`).
   Each read runs in its own reader worker process, which the broker kills after the read. The
   broker keeps two workers started (`PublicReader(warm=2)`): a warm worker has Python, its
   imports and the CA certificates loaded and waits at its gate, with no DNS or network work
   before it.
5. The WebGateway gives the reply to the program as `text`. HTML (also `application/xhtml+xml`) becomes
   its visible text and plain text has its whitespace normalized. JSON (`application/json`,
   `application/*+json`) and XML (`application/xml`, `text/xml`, `application/*+xml`, for example
   RSS and Atom feeds) keep their exact text; the WebGateway does not parse them, so no XML entity is
   expanded or read. Other media types fail with `unsupported_content_type`.

A grant cannot authorize a normal public read, and a normal 120-second release cannot authorize a
grant read. A new package version needs a new grant. `secure_fetch` and `secure_search` keep their
card for each call.

## Review and revocation

- Approve of an instructions draft: the version is approved and becomes current.
- Approve of a program draft: the controller sends the chain with its packages and `ctxGroups` to
  the skill runner (`runtime/skill-runner`, `/v1/check` with the schemas, then `/v1/test`).
  Passed: approved and current. Failed: rejected with the problems or the test report. A runner
  fault keeps the draft (503). The checks are `syntax`, `imports`, `calls`, `attributes`,
  `determinism`, `hierarchy`, `ctx_groups`, `package`, `schemas` and `tests`.
- A draft that a plane model writes (`skill_draft`, `skill_create_background`) is reviewed by
  the skill runner of that plane: the approve body `{"plane": "<plane>"}` sends `/v1/check` and
  `/v1/test` on the route of `/v1/run`, with the plane runtime token. A version that an operator
  approves without a plane uses the runner of `NAIM_SKILL_RUNNER_URL` and
  `NAIM_SKILL_RUNNER_TOKEN` of the controller process.
- Model block: a plane runner run that breaks its contract (`journal_mismatch`,
  `undeclared_effect`, `undeclared_group`, `output_schema`, `result_shape`, protocol, or a class
  of the hierarchy) blocks the called version only for the model that ran it, with the reason
  `executor: <violation>`. `skill_revoke` also blocks a version only for the model that calls it.
  The version stays approved, and the other models can use it. The model is the plane that runs
  it: the member plane for a model of a multi-model plane. All users of this model have the same
  blocks.
- A model with a block uses the newest other approved version that it does not block. If there is
  none, the model does not have the skill. A block of a parent version also applies to the child
  versions that extend it. A new version has no block. The table `skill_model_blocks` keeps the
  blocks. A deleted plane or skill deletes its blocks. A block has no API to remove it: create a
  new version.
- A violation that a client executor reports fails the call with `skill_violation_reported` and is
  logged. It blocks nothing, because the client is not trusted. The chain version that the program
  names as the source is a hint from untrusted code: it is written into the reason
  (`(named source: <skill> version <n>)`) and gets no block.
- The plane skill catalog (`GET /api/v1/planes/<plane>/skills` and `/<skill_id>`) has
  `model_blocks[]` for the models of the plane: `{model_plane, version, reason, created_at}`. The
  owner uses this data to decide if a version must be revoked for all models.
- Revoke: only the operator API revokes a version for all models and planes. The version becomes
  `revoked`; the skill goes back to its last other approved version, or has no current version.
- Child skills (cascade): when the current version of a parent changes, each child whose current
  version extends the old parent version gets an automatic `cascade` version with the new parent,
  and this version is reviewed. Passed: the child moves. Failed: the child stays on its version;
  after a revocation it is blocked (`blocked_reason`).
- After an approval or a revocation, the controller asks the skills runtime of each running plane
  with skills to sync.

## Skill creation by the model

Design: naim-docs `NAIM/Architecture/Program Skills.md`, section "Создание скилла". Plane tools,
results, progress, notices and the job API: "Skill creation" in `external-inference-contract.md`.
Code: `control/src/skills/skill_authoring_service.cpp`.

- Switch: `skills.programs.model_authoring.enabled` (default on). Off: the model gets no creation
  tools and uses only the approved skills of the plane. The controller checks the stored desired
  state also at each creation call.
- Budget: each model call of a background job has `max_call_tokens` completion tokens (at most
  the segment of a named profile), and the job time limit (600 s) bounds the job; the answer
  budget of the plane does not stop its plane rounds. A response whose answer budget
  (`max_total_completion_tokens`) is smaller than `max_call_tokens` gets only
  `skill_create_background` and `skill_revoke`.
- Skill id: a background job has the `skillId` of `skill_create_background` (required), and each
  draft of the job uses it. A draft without `skillId` in a response gets the id of its name
  (Cyrillic letters become Latin letters; other names get `skill-<hash>`). When that id is taken by another
  skill, the draft is refused with `skill_id_taken` and `freeSkillId` and costs no draft, because
  the code names the id in `skill_id` and in the test imports. A skill of that id that a model of
  this plane created and never approved gets the new draft.
- A job that ends without an approved draft keeps `modelEnd` in its result: the first 1000 bytes
  of the last model text, `stopReason`, `finishReason` and `completionTokens`.
- The model creates skills in a response (plane tool rounds) and in background jobs of the
  controller. A draft goes through the same SkillsFactory path as an operator draft:
  `POST /api/v1/skills-factory` for a new skill (group `model/<plane>`), `POST .../versions`, then
  `POST .../approve` (checks and tests). The requests go to the SkillsFactory upstream when the
  controller has one.
- Approval: the model approves its own draft only through this review; a draft that fails the
  checks or the tests is `rejected`. At most 5 drafts of one skill in one creation (one request or
  one job) and 10 drafts in all in one response; after 5 failed drafts a job stops `rejected` with
  the problems.
- Binding: at its first approval a model skill is attached to the plane, and a new binding gets
  `allowed_effects` = the skill effects that `model_authoring.allowed_effects` contains. Later
  versions keep the attachment and the binding that the operator set (a detached skill stays
  detached). A skill with other effects cannot run until the operator allows them in the binding
  (`PATCH /api/v1/planes/<plane>/skills/<skill_id>`).
- Ownership: the model can create new skills, also children of any program skill of the plane. It
  can create versions, and block versions with `skill_revoke`, only of skills that a model created
  in this plane: the author of the first version has `createdIn` `reply` or `background` and
  `plane` = this plane. For a new version, no other plane may have the skill attached, and every
  skill that extends it must be a skill that a model created in this plane; else the new current
  version would reach other planes and the child skills of the operator (`not_allowed`). The model
  cannot change operator skills or built-in skills. The operator API can still change model skills.
- Author: `{"createdIn","plane","model","session","owner","jobId"?}`; `owner` is the owner kind of
  the request, with `:<user id>` for a user.
- Rules: the response and the background job get the same package rules
  (`SkillAuthoringInstruction`): the `skill_draft` fields, the four usage headings, the
  `module:Class` entrypoint, the class attributes `skill_id = "<skillId>"` and `effects`, the
  `ctx` API, the test import path `skills.<skillId with _ for ->.<module>` and one complete
  example draft that passes the checks and the tests. A rejected draft gives the model the
  problems and `tests.report`, `tests.violation` and `tests.error`.
- Job `attempts` counts the drafts that became versions; a draft that the input rules refused
  made no version. The bound of 5 drafts counts all `skill_draft` calls.
- Office reflection (`office.reflection`; design: naim-docs `NAIM/Architecture/NAIM Agent
  Office.md`, section "Reflection"):
  - The skill auditor of the plane office starts a fix with the tool `naim_skill_fix`. The
    office sends it to `POST /api/v1/planes/<plane>/reflection`.
  - A fix is a background job. Its owner is `service_account:plane-office:<plane>`. Its task
    holds the findings and the required change of the auditor.
  - The ownership rules above apply. The office fixes only skills that a model of the plane
    created.
  - One plane has at most 2 open fixes of the office.
  - The run log of the auditor is the `skill_calls` table: the last 20 calls of the skill in
    the plane.

## Built-in skills

The controller seeds `code-agent-*`, `knowledge-vault-replica-*` and `naim-mcp` as instructions
skills, once for each database in a controller process. A new approved `seed` version appears only
when the built-in text changes, so an operator version stays current until then.

## Desired State Contract

```json
{"enabled": true, "factory_skill_ids": ["skill-alpha", "skill-beta"],
 "programs": {"enabled": true,
              "model_authoring": {"enabled": true, "allowed_effects": ["read", "device"]}}}
```

- `factory_skill_ids[]` is valid only when `skills.enabled=true`
- items must be unique non-empty strings
- `programs` is an object with the optional fields `enabled` (boolean), `runner_image`,
  `model_authoring` and `services`; `programs.enabled=true` requires `skills.enabled=true` and
  adds the plane service `skill-runner-<plane>` (see "Plane skill runner")
- `programs.runner_image` is a non-empty string, default `naim/skill-runner:dev`: the image of
  `skill-runner-<plane>`. It is kept while programs are off. The controller projection and the
  state JSON omit the default; the plane editor keeps the value. The release refresh sets it to the release image
  (`<registry>/naim/skill-runner:<sha>`) in each plane with `skills.programs.enabled=true`,
  when the field is empty or names a NAIM `skill-runner` image; a custom image stays.
- `programs.model_authoring` is an object with the optional fields `enabled` (boolean, default
  `true`), `allowed_effects` (unique values of `read`, `write`, `network` and `device`, default
  `["read", "device"]`) and `max_call_tokens` (integer 1024 to 16384, default 8192: the
  completion tokens of one model call of a background creation job). It has an effect only with `programs.enabled=true`, but it is kept while
  programs are off. The controller projection, the state JSON and the plane editor omit it when it
  has the default values.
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

The catalog and package reads send `Authorization: Bearer <plane runtime token>` and the
`X-Naim-Plane-Runtime-*` headers that name the replica. The controller accepts them without a
plane credential only when the token matches (constant-time compare) and the headers name the
`skills` instance of the plane; the headers alone are not a credential.

### Plane runtime token

One secret per plane: the controller setting `plane_runtime_token:<plane>` (created on first use,
rotated by `RotatePlaneRuntimeToken`, deleted with the plane). The controller puts it only into
the host assignments: `NAIM_PLANE_RUNTIME_TOKEN` of the `skills` and `interaction` instances and
`NAIM_SKILL_RUNNER_TOKEN` of the `skill-runner` instance. The stored desired state and the hostd
observations never hold it, and model containers lose it (`RemoveServingAuthority`). The
interaction direct proxy uses the same token.

### Plane skill runner

With `skills.programs.enabled=true` the renderer adds `skill-runner-<plane>` on the node of
`skills-<plane>`:

- image `skills.programs.runner_image` (default `naim/skill-runner:dev`: hostd builds
  `runtime/skill-runner/Dockerfile`; the release builds and pushes `skill-runner` for amd64 and
  arm64), command
  `python3 -m naim_skill_runner serve --host 0.0.0.0 --port 18140`, published port
  `127.0.0.1:<23000 + hash % 1000>`, `mem_limit` 2048 MiB, no disks. The port base 23000 is below
  the ranges of the other plane services (skills 24000-33999, webgateway from 34000), so a runner
  port cannot take the port of another plane service on the same node;
- environment `NAIM_SKILL_RUNNER_REQUIRE_CGROUP=1`, `NAIM_SKILL_RUNNER_JOBS=2` and the token;
- compose hardening: `user: 18170:18170`, `read_only: true`, `tmpfs: /tmp`, `cap_drop: [ALL]`,
  `security_opt`: `no-new-privileges:true`,
  `seccomp=/etc/naim/security/naim-skill-runner.seccomp.json`, `apparmor=naim-skill-runner` and
  `systempaths=unconfined`. Only this service may use `systempaths=unconfined`: bubblewrap mounts
  a new `/proc` for each program, and the kernel allows that in a user namespace only when no
  part of the current `/proc` is covered by another mount. The compose renderer refuses any other
  `unconfined` option.

The seccomp profile (`scripts/security/naim-skill-runner.seccomp.json`) is the Docker 26.1.5
default profile plus `clone` with namespace flags, `unshare`, `setns`, `mount`, `umount2` and
`pivot_root` for bubblewrap and the service namespaces. The AppArmor profile
(`scripts/security/naim-skill-runner.apparmor`, AppArmor 4 ABI) is `naim-container-runtime` with an
explicit `userns` rule, `unix` sockets, the mounts of bubblewrap, the cgroup2 mount at
`/run/naim-cgroup`, raw netlink sockets (the loopback setup of bubblewrap) and writes to
`/proc/sys/user` (the user namespace limit of bubblewrap). Because `systempaths=unconfined` removes
the Docker masks, it denies `/proc/keys`, `/proc/timer_list`, `/proc/interrupts`,
`/proc/latency_stats`, `/proc/sched_debug`, `/proc/acpi`, `/proc/scsi` and `/proc/asound`.
`naim-cli node install`, `naim-cli node security`,
`scripts/security/install-gpu-apparmor-profile.sh` and
`scripts/deploy/deploy-buildhost-hostd.sh` install both; the image of `naim-cli` contains the seccomp
profile, because Docker Compose reads it in
hostd.

Call cgroups. The entrypoint runs the service in `unshare --user --map-root-user --mount
--cgroup`; the service mounts a new cgroup2 file system at `/run/naim-cgroup`. Its root is the
container cgroup. After `compose up`, hostd runs the root-owned helper
`/usr/lib/naim/security/skill-runner-cgroup.py <container>` (installed by
`naim-cli node install` and `scripts/install-runtime-security.py`, also in the image of `naim-cli`). It checks that the container is a
confined `skill-runner` service and changes the owner of the container cgroup directory and of its
`cgroup.procs`, `cgroup.threads` and `cgroup.subtree_control` to uid 18170 (kernel cgroup v2
delegation). The service then moves all its processes to `supervisor/`, enables
`+memory +pids +cpu` and starts each program in `calls/<id>/` with `memory.max` = `memory_mb` +
64 MiB, `memory.swap.max` 0, `memory.oom.group` 1, `pids.max` 8 and `cpu.max` one CPU. A start
barrier holds the program process until its PID is in the call cgroup. A memory kill gives the
task error `memory_limit`. The call cgroup is removed (`cgroup.kill`) after the run. The
entrypoint starts the service under `tini -s`, PID 1 of the container: a stop can end the outer
bubblewrap before the sandbox PID 1, and tini waits for these processes, which the service does
not know (before, the service was PID 1 and kept them as zombies). `docker exec`
(the health check) joins `supervisor/`. A hostd in a container needs the host cgroup namespace
(`cgroup: host`). Docker makes a new root-owned cgroup for each container start, so the periodic
hostd observation runs the helper again when the container start time changed or `/v1/health`
reports `cgroup:false`, at most once per 30 s for each container (record file
`<state-root>/skill-runner-cgroups.json`). A helper failure is logged and added to the status
message of the host observation; it does not fail the plane apply.

The seccomp filter of the program process is built by libseccomp at service start and given to
bubblewrap (`--seccomp`): EPERM for the namespace, mount (also the new mount API: `fsopen`,
`fsconfig`, `fsmount`, `move_mount`, `open_tree`, `fspick`, `mount_setattr`), tracing,
`pidfd_getfd`, keyring, BPF, module, io_uring and similar calls, `clone` with namespace flags, and
ENOSYS for `clone3`.

Warm sandboxes. The service keeps one started sandbox for each job slot (`BubblewrapLauncher` with
`warm`). A warm sandbox has the same bubblewrap flags, seccomp filter and call cgroup as a sandbox
that starts for its run. It waits for the start message with Python and `naim_skill` loaded. Its
package folder (`/opt/naim-skill-packages/skills`) is an empty host folder, mounted read-only; at
the start of a run the service copies the packages of the call into it (links stay links). The run
sets the memory limit of the call in the cgroup, and the program sets `RLIMIT_AS` from the start
message before it imports skill code. Each warm sandbox serves one run only and is stopped after
it; the service starts the next one in the background. When no warm sandbox is ready, the run
starts its own sandbox. The program loads `unittest`, `naim_skill.testing` and numpy only when a
skill uses them; the first import of `numpy.random` seeds it with 0. The image keeps compiled
`.pyc` files of `naim_skill` and the service (`python3 -m compileall`).

Runner HTTP API (`runtime/skill-runner/naim_skill_runner/server.py`):

- `GET /v1/health` (no token): `{"status","runtime","python","cgroup","seccomp"}`.
- `POST /v1/check`, `POST /v1/test`: SkillsFactory review.
- `POST /v1/run` (Bearer token): `{"chain","arguments","inputSchema","outputSchema","limits",
  "journal"}` → `Outcome` JSON (`status`, `result`, `pending`, `journal`, `error`, `violation`,
  `violationSource`, `log`, `stderr`, `durationMs`) and `progress: [{"stage","percent"}]` of this
  run. The runner has no backends: every operation outside `clock` and `random` suspends the run
  with `pending`. 400 for an invalid request, 503 `busy` when all job slots are used, 503
  `cgroup_unavailable` (also for `/v1/test`) while the call cgroups do not work.
- The service writes `/tmp/naim-ready` while it listens.

The controller calls the runner with `RunPlaneSkill(nodes, db_path, plane, request, timeout_ms)`
(`control/include/naim/control/skills/plane_skill_runner_client.h`): direct on the controller node, else
through the hostd runtime proxy policy `skill-runner` (`GET /v1/health`, `POST /v1/run`, body at
most 8 MiB, response timeout 60 s). On the proxy route the controller does not send the token:
hostd drops any `Authorization` header of the request and adds the token of the `skill-runner`
instance from its locally applied plane state, so the token is not written into the assignment. It
throws `PlaneSkillRunnerUnavailable` when the plane has no runner, the runner does not answer, the
token is refused, or the cgroups are not ready. A call sends one runner request for each run, and a
run ends at each context operation, so a call with several operations sends several proxy requests
in sequence. Hostd runs up to `RuntimeProxyWorkerLimit()` (8) proxy requests of its node at the same
time, each with its own controller session, so these requests do not wait behind slow requests of
other runtimes. An update of a plane starts only after the claimed proxy requests end.

### Client executors

The same runner (`naim_skill`, `naim_skill_runner`, `locks/`) runs programs on client devices; a
client copies these folders from naim-node by commit. The trusted runner runs outside the
sandbox:

    python3.13 -S -s -P -m naim_skill_runner run --launcher <name> -

with `PYTHONPATH=<runner>:<libraries>`; the request is on stdin and the `Outcome` on stdout. The
command has no backends: it stops at the first operation outside `clock` and `random`, and the
client runs it again with the longer journal (the same replay as the plane).

- Boot: every launcher starts the program with `python -S -s -P -c BOOT`. The start code puts only
  the folder of `naim_skill` and the folder of the pinned libraries on the module path (`--libs`;
  default: the folder of the `jsonschema` of the runner, in a plane the site packages of the
  runner virtual environment) and sets the resource limits before it imports skill code.
- `--launcher bubblewrap` (default; Linux): the plane launcher. On the command line it needs the
  exported filter `--seccomp FILE` (a client has no libseccomp; without the file the runner
  refuses to start); `python3 -m naim_skill_runner seccomp --arch
  x86_64|aarch64 --out naim-skill-seccomp-<arch>.bpf` exports it on a build host with
  `python3-seccomp`. Limits: `RLIMIT_AS`, `RLIMIT_NPROC` 0 and the runner deadline; a client has
  no call cgroups. bubblewrap starts in a new session without a controlling terminal and without
  `--new-session`, so the sandbox PID 1 stays in the launcher process group and the group stop
  (`killpg`) reaches it. Ubuntu 24.04 needs the AppArmor profile of `runtime/execution/packaging`.
- `--launcher seatbelt` (macOS, `sandbox_macos.py`): `/usr/bin/sandbox-exec -p <profile>`. The
  profile denies all; it allows the exec of the real interpreter, reads of `/System`, `/usr/lib`,
  `/private/var/db/dyld`, the interpreter prefix (its `sys.base_prefix`), the libraries,
  `naim_skill`, the package folders and the root folder entry (Python stops with SIGABRT without
  it), `sysctl-read` and read and write of the call temporary folder only. Metadata reads are
  allowed outside the home folder; in the home folder only for the read folders and their
  parent folders (the last matching rule wins). No network, no `process-fork`, no
  `mach-lookup`. macOS refuses `RLIMIT_AS`: a watchdog thread reads `proc_pid_rusage`
  (`ri_phys_footprint`) every 100 ms and stops the program above `memory_mb` + 64 MiB with the
  task error `memory_limit`; it checks that the child was not reaped before it stops it.
- `--launcher appcontainer` (Windows, `sandbox_windows.py`): `--sandbox-helper
  naim-skill-sandbox.exe` (`runtime/execution`, target `Naim::Execution::SkillSandbox`) starts
  Python in the less privileged AppContainer `Maglev.SkillExec` without capabilities, in a job
  with the memory, CPU time, one process and UI limits, with separate stdin, stdout and stderr.
  The packages and `naim_skill` are copied into the call folder (read only for the profile); the
  helper writes `{"exit","limit"}`, and `limit` gives the task error. The CPU time limit only
  posts a message (`JOB_OBJECT_POST_AT_END_OF_JOB`); the helper then stops the job and reports
  `timeout`. The launcher runs the base `python.exe` (a virtual environment `python.exe` starts
  a child process, which the job refuses) and grants its folder. The helper grants the profile
  read access at run time without administrator rights; for a folder that the user cannot change
  (Python in Program Files) the installer must grant the `Maglev.SkillExec` profile read and
  execute access on the Python and library folders. The session of the runner
  uses threads for the pipes, so it works on every platform.
- `naim_skill_runner info --launcher <name>` prints `{"runtime":"python-3.13","python",
  "libs":"naim-skill-libs-2026.11","launcher","seccomp","selfTest"}`; `seccomp` is true when a
  filter is loaded. The self-test runs the probes
  network, write outside temp, home read, exec (launchers that refuse it), new process, memory
  and time; `passed` is true only when all pass. A client declares `naim_ctx.executor` only
  after a passed self-test.
- `files.read_bytes(grant_id, path, offset=0, length=None)`: one operation returns at most
  2 MiB (`{"grantId","path","offset","length"}`); without `length` the method reads the whole
  file in parts of 2 MiB, one operation each.
- Library locks: `runtime/skill-runner/locks/<platform>.txt` (`linux-x86_64`, `linux-aarch64`,
  `macos-arm64`, `windows-amd64`) pin `requirements.txt` with all dependencies and wheel hashes
  (`uv pip compile ... --generate-hashes`, command in each file). Install with `pip install
  --require-hashes --only-binary=:all: --target DIR -r locks/<platform>.txt`. The plane image
  installs `locks/linux-$(uname -m).txt`.
- Contract suite: `runtime/skill-runner/tests/contract/` runs the self-test probes and the JSON
  cases of `tests/contract/cases/` (chain, arguments, journal, expected `Outcome`) on the
  launcher of `NAIM_SKILL_LAUNCHER` (`bubblewrap`, `seatbelt`, `appcontainer` with
  `NAIM_SKILL_SANDBOX_HELPER`, or `none`); without it, the sandbox of the platform. A client runs
  the same suite on its packaged runtime.

### Interaction-time activation

- Only the current version of an `instructions` skill without `blocked_reason` is added to the
  system prompt: `Skill: <name>`, `Instructions:` and the usage text.
- Program skills are never added to the prompt as instructions. With
  `skills.programs.enabled=true` the model gets the skill index and the plane tools `skill_read`
  and `skill_run`, except in a request with `response_format` or `tool_choice: "none"` (see "Plane
  Tools" in `external-inference-contract.md`). An explicit
  `skill_ids[]` item that names a program skill is skipped without an error.
- A plane with `interaction.response_protocol: public-v1` needs its response skill: an attached,
  enabled instructions skill named by `interaction.response_skill_id` with an approved current
  version. Without it each request fails with `public_response_configuration`. Program skills
  and plane tools do not change this rule: the response skill is the output style of the plane;
  the plane tools only add the skill index and the final-call rule.
- A request names instructions skills in `skill_ids[]`. Without it, the model selects skills from
  the skill index of the plane. The field `auto_skills` is removed, and a request with it is refused.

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
  `desired-state.v2.skills.factory_skill_ids[]`. The `Program skills` section under `Features` sets
  `skills.programs.enabled`, the switch `Model creates skills` and the `Effects of model skills`
  (`skills.programs.model_authoring`).
- Plane skills panel: attach, edit the binding (with the allowed program effects of a program
  skill), enable, disable and detach.
- Plane dashboard: `enabled`, `enabled_count` and `total_count` of the plane-local attached skills.
- Models page: one `Skills Factory Worker` designation (no runtime behavior yet).
