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
