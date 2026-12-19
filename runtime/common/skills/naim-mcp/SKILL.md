---
name: naim-mcp
description: Inspect and manage an authorized NAIM system through its private MCP, including model libraries, knowledge, storage and training graphs. Use for NAIM operations through an installed MCP connection.
---

# NAIM MCP

Use the configured NAIM MCP connection. Its API key determines the permitted
modules and actions. Get the key from the user's client secret configuration;
never include it in prompts, documents, graphs or logs.

NAIM includes this skill in Skills Factory by default. A model can use it to
manage its own plane or other models within the user's assigned permissions.
The calling runtime must supply the MCP connection and key. Finding or attaching
this skill does not install tools, issue a key or grant access.

## Find the operation

- Use `naim_discover` with a module or short query. Load only the operations that
  the task needs with `naim_describe`.
- Use `naim_read` for inspection and `naim_apply` for changes. The operation's
  schema defines its arguments. Do not invent REST paths or block types.
- Prefer summaries, filters, JSON-pointer `select` fields and small pages. Use
  `next_offset` to continue a list. Read full graphs or logs only when needed.
- Keep a stable `request_id` for each intended change. Reuse it when a transport
  fails. If NAIM reports an uncertain pending request, inspect the target before
  making another change.

The HTTP MCP address is shown in Settings → MCP. Connect using
`Authorization: Bearer ${NAIM_MCP_API_KEY}` in a client that supports custom
headers. The API-key connection does not provide OAuth sign-in. A client that
starts a local program can run `naim-cli mcp serve --stdio` with the key in the
variable `NAIM_CONTROLLER_BEARER_TOKEN`.

## Modules

The owner gives each module to a key: `read` for inspection, `manage` for
changes. `naim_discover` shows only the operations of the permitted modules.

- `system`, `storage` and `events` give status, files and jobs. `notifications`
  gives the messages that NAIM sent to the owner. These modules are read only.
- `planes`, `models`, `skills`, `training` and `knowledge` manage their objects.
  `planes` also manages the skills of a plane.
- `nodes` sets the pool, the storage role and the availability of a node.
  `scheduler` plans and applies moves between nodes. `knowledge-service` selects,
  starts and stops the Knowledge Vault.
- `campus` gives the offices of all planes, the questions of their goals and
  rollouts. `chat` talks with a plane. `delegation` gives tasks to permitted
  controllers. A key sees only the chats of its owner and its own tasks.

Some operations need a person in NAIM: approvals and the values that decide about
them, network access and effects of skills, credentials, and trust in nodes or
other controllers. These values are the rules in `office.policies`, the image and
the orchestrator prompt of an office, and the effect, risk and description of a
tool that the office has. A new tool of an office starts as `dangerous` with the
risk `high`.
MCP refuses them or has no tool for them. Ask the user to do them, and do not
look for another way.

NAIM refuses a field of the query or the body that the operation schema does not
have, and it names the field. Correct the name. Do not send the value in another
field.

A repeated `chat` call with the same `request_id` gives a receipt and not the
answer. Read the chat with `chat.sessions.read` and the `session_id` of the
receipt. A chat with `store: false` gives its answer one time only.

## Navigate knowledge

Use `knowledge.graph.overview` for a bounded map and
`knowledge.graph.neighborhood` to follow a record's links. Use
`knowledge.route` to plan a search, then `knowledge.context` to obtain evidence
within one token budget. Load the operation schemas before use.

`index_entry` relations with `origin: index_payload` come from explicit
`payload.links`. Logical target IDs follow current heads. A block-only target
stays on that version. Links do not grant access to another scope or plane.
Check `partial`, `warnings`, and `index_links.state` before treating a graph as
complete. Continue with the returned cursor and snapshot, or refresh when the
snapshot changes. Index construction does not add canonical relations.

## Models and planes

Check `models.huggingface.status` before a gated Hugging Face download. If no
account is connected, or the account has not accepted the model terms, ask the
user to do that in NAIM Settings and on the Hugging Face site. Read the access
terms and the files of a public repository with `models.inspect`. Start the
import with `models.download` and follow it with `models.jobs`. Each variant and
the complete repository of `models.inspect` have `download`: the body for
`models.download`.

Read the plane with `planes.get` before a change. Send only the changed fields
of `desired_state_v2` to `planes.update` as a JSON merge patch. Hidden
credentials stay unchanged. Send `desired_generation` from `planes.get` as
`expected_generation`, so that your change does not overwrite a change of another
user. Check the change with `planes.validate` first. If a warning has
`detaches_data`, ask the user before you save.

For a new plane or another model, get the values from `planes.template` with
the model from `models.list`. It gives the engine, the format and the files.

## Choose and execute work

Use current NAIM state, resources and permissions to choose operations. A skill
is not a fixed workflow: the model selects a suitable graph for the user's
model, dataset, goal and available hardware.

For training, read [training.md](references/training.md). Start from available
storage-node datasets and model references. Build and validate the graph before
starting GPU work. Include verification, saving and a Model report block when
the task needs a checked model result.

GPU limits apply across runs and include retries and evaluations. Do not try to
increase a key's allowance or bypass a refusal with another operation. Report
which user setting or resource is needed to continue.

Read run progress and new events at an interval suitable for its duration;
avoid repeatedly downloading an unchanged graph or entire log. A disconnected
MCP client does not imply that the run stopped. Revoking or disabling the key,
or disabling its Training management permission, does stop its unfinished runs.

## Results and deletion

Use measured quality and resource reports. Distinguish a completed process from
an unmet model-quality target. State the test data and hardware scope.

Model weights are immutable versions. Model metadata can be edited. Cleanup
uses checked artifact identities and dependency protection. Under training-only
deletion, clean only extra artifacts from this key's runs after selecting the
retained model. General deletion requires its separate permission.

For resource discovery, use `options.query` to match IDs, names, kinds or formats
before paging. `training.blocks` uses `options.type` for one block type.
`training.plans` and `training.executors` use it for one id. Set `detail=true`
only when the full schema or manifest is needed.

## Read the response

Results contain `data` and `pages`. Without `select`, `data` keeps the operation's
normal object shape. With `select`, `data` maps the requested JSON pointers to
their values, for example `data["/run/status"]`. Page paths are JSON pointers
relative to `data`; use each page's `next_offset` to continue.

For progress, select `/run/id`, `/run/status`, `/run/phase`, `/run/budget` and
`/run/stages`. Metrics, logs and events use a stage's worker `job_ids`, not the
run ID. Result summaries include `detail_fields`; request only the required
field with `detail=true` and a `select` path under `/results`.

Use the Controller run or key budget for total GPU cost. Executor reports can
contain cumulative values; do not add them across actions without checking
their scope. Missing measurements in a Model report remain unknown.
