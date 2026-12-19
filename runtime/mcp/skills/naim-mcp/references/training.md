# Training graphs

## Discover inputs and actions

Read `training.resources` or `storage.resources` to find existing model,
dataset and artifact references, execution nodes and storage nodes. Use managed
storage browsing when the dataset is not yet registered. A filesystem path on
the operator's computer is not a required input.

Find a registered plan with `training.plans`, or discover graph block types with
`training.blocks`. Read only the block schemas needed for the task. Registered
executors define their model formats, operations, input and output ports,
parameter help and resource requirements. Connect matching typed ports.

## Prepare a graph

Create a draft with an output name, storage node and GPU budget. Select a graph
that suits the model and task. It can include preparation, training, evaluation,
selection, storage publication, model saving, a Model report and cleanup.

Keep the saved draft revision. Each update and Start uses the current revision.
A revision conflict means that the draft must be read again before editing.

Use the existing selection and quality-check blocks to compare measured
results. Select the best candidate before cleanup. Preserve its dependencies.
An experimental result can be saved even when a target is not met; this does
not make it accepted for production.

## Check and start

Call `training.validate` on the saved revision. Correct reported field, port,
resource or budget errors using the returned locations and current schemas.
Start the same revision only after validation passes.

Read the run ID from Start. The run belongs to the API-key owner and is visible
in NAIM History. Keep the graph and run IDs for later inspection.

Budget applies to training and all GPU checks. Leave time for evaluation and
reporting. A short test validates the mechanism; it is not evidence of a useful
quality gain. Only the user can raise the key allowance.

The run limit and shared experiment limit are separate. Read the latter with
`training.budget.read`, using the run's `experiment_budget_id`. With explicit
user approval, `training.budget.increase` can raise the owned experiment limit;
`training.recover` with `gpu_budget_hours` raises the run limit for a new attempt.
Both limits and the unchanged key allowance must cover the work. Raising a
limit does not extend a lease already issued to an active attempt.

## Follow execution

Use run summaries and metrics. Fetch new events or a bounded log page if work
fails or stops progressing. Read full details only for the affected action.
Recover through supported graph controls after reconciling the previous
attempt. Do not launch another attempt while the original may still run.

## Verify and retain

Inspect saved-model identity, measured quality, package size, precision,
quantization and the Model report. Report missing measurements as missing.
Memory peaks are observations, not a guaranteed minimum device requirement.
Timing scope and training hardware must be stated when reporting speed.

Inspect the cleanup plan before execution. Use artifact references from NAIM;
never infer deletion targets from similar names or directories. Preserve the
selected model, datasets and objects used by another run or plane.

## Checked cleanup

Connect `release_workspaces` after saved results and required reports. This
removes completed working copies after checked canonical publication. Then
connect `cleanup_artifacts`, with the selected model on its `keep` port and the
release report on `after`. Start with `execute=false` to inspect the targets.
Set `execute=true` only for the intended extra candidates.

Outside a graph, use `training.cleanup.plan`, inspect its targets and retained
reasons, then call `training.cleanup.execute` and poll `training.cleanup.status`.
A reference change requires a new preview. A stopped cleanup retains its plan
for reconciliation; do not make a second plan to bypass it.

General `models.delete` needs Model Library management and general deletion.
For a saved model it returns a checked deletion plan and source run id. Read
`models.deletion.status` until all workers confirm removal. A protected or
unreleased copy prevents deletion. Reports and immutable history remain.
For any other model it returns a `job` of the kind `deletion`. Read `models.jobs`
until that job is `completed` or `failed`. A failed job gives its reason and does
not start again without a new request.


## Local disk lifecycle

Use `training.storage.nodes` with a run id for current node capacity, safety
reserves and measured cache usage. `training.storage.plan` previews local
workspace release. Inspect every retained reason, then use
`training.storage.execute` with the returned `plan_id`. Read
`training.storage.status` until worker receipts confirm release.
`training.storage.cancel` stops an unfinished cleanup. Execute the same plan
to resume it after its reported cause is resolved.

Local cleanup retains checked permanent results, logs and recovery data on
storage nodes. It requires the key's existing deletion permission. With
Training-only deletion, release only runs from this key. Do not replace a
denied cleanup with shell deletion or another API.

Administrators can read and update node reserves with `storage.policy.read`
and `storage.policy.update`. These settings do not increase GPU allowances.
A partial disk estimate is not a verified peak-space requirement.
