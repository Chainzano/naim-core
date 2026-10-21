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
headers. The API-key connection does not provide OAuth sign-in.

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
