# Training groups

Use a group on a GPU training block. Select **Joint training** or **Independent runs**. Specify each node once and list its local GPU identifiers. The first node is the coordinator. The controller reserves the local devices as one allocation per node. The GPU budget covers all devices. The placement accepts 1 to 64 nodes, 1 to 64 GPUs per node and a total of 2 to 1,024 GPUs. These are input limits. They do not indicate tested scale.

```sh
naim-cli training draft place DRAFT TRAIN --mode joint --worker gx10-bcc9=0 --worker ms-395-0=/dev/dri/renderD128
naim-cli training draft place DRAFT TRAIN --mode independent --worker HOST=0,1 --worker SECOND=0
naim-cli training draft place DRAFT TRAIN --clear-group
```

The runner starts one isolated process per local GPU. Each device must hold the full model and local optimizer state. Independent runs change the seed by global rank and write separate results. The first local process uses the assigned output directory. Other local processes use `workers/<global-rank>`. The graph consumes the result from the first process on the coordinator. Keep the other outputs for comparison before workspace cleanup.

For joint PyTorch training, workers sample with separate seeds. Their samples can overlap. After each local optimizer update the workers average trainable parameters in FP32, with equal weight per GPU. Each optimizer keeps its local moments. This algorithm differs from gradient averaging. For XGBoost, each GPU proposes a boosting round on its own row shard. All participants load the candidate with the lowest loss on the full training split. The validation and test splits do not select trees. Joint training needs a matching number of updates on each rank. Full-model updates can use much more bandwidth than adapters.

Install a local image pinned by registry digest in `NAIM_TRAINING_IMAGE` on each host. For registered executors, install the new immutable manifest and image. Add its exact digest reference to the space-separated `NAIM_TRAINING_GROUP_EXECUTOR_IMAGES` list. The train operation must declare `resources.training_group`. Each GPU needs support for the selected framework, precision and kernels. XGBoost uses CUDA. Provide the same verified model and data on every host. The group does not pool GPU memory.

For joint training across hosts, use the certificate files in [Two-host LoRA](two-host-lora.md). Put a profile for each remote node on the coordinator. Each remote node needs only the coordinator profile. Use the same coordinator LAN address throughout. Keep the listener bound to all interfaces inside the container. Hostd publishes each remote rank r on the coordinator address at TCP port 39546 + r. Restrict access to the participating hosts. Run one joint network group per coordinator address at a time. Local ranks use Unix sockets. Independent runs do not exchange model updates.

A broken link permits retry for up to five minutes per exchange. For built-in joint training, the controller selects the highest common retained checkpoint across all workers. Independent runs use their latest local checkpoints. Keep membership and device order unchanged. Registered executors can start a new attempt from verified weights where supported. Full optimizer recovery for a registered group needs verified state for every rank and is disabled.
