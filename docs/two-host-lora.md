# Two-host LoRA training

Use one GPU on each of two connected Linux workers. Use the built-in Train block with method `sft_lora`. Each GPU must hold the full base model and a local microbatch. The workers can use different backends. The primary owns AdamW, checkpoints and publication. The peer sends gradients and never publishes an adapter.

## Worker setup

1. Set `NAIM_TRAINING_IMAGE` on each Hostd to its approved image built from this revision. Use CUDA on the NVIDIA worker and ROCm on the AMD worker. Use an immutable image reference. Paired jobs use the local image on each worker.
2. Set `NAIM_LORA_PROFILES` to an absolute, operator-controlled directory outside input, output and storage mounts. Hostd and its Docker daemon must see the same paths. Create a subdirectory named for the other registered node on each host. Do not copy private keys between nodes.
3. Put `identity.pem` (local certificate), `key.pem` (local private key, mode 0600), `peer.pem` (the exact other certificate), and `endpoint.json` in each subdirectory. Use a dedicated matching pair of TLS certificates, one per host, trusted directly by its peer. The primary certificate must include its LAN IP address in the subject alternative names. Enable TLS 1.3. Give both endpoints the same JSON, for example `{"host":"192.0.2.3"}`. Use the actual primary LAN IP address. Keep port 39546/TCP available on that address. Restrict inbound traffic to the peer. Use one primary group per address at a time.
4. Prepare identical local copies of the safetensors model, tokenizer and prepared JSONL data on both workers at the same approved paths. Place prepared workflow inputs in the same versioned dataset cache. The normal verification and materialization step runs on the primary. The peer checks the same dataset and model fingerprints before a gradient can be accepted. A missing input fails the run.
5. Check both workers report `training_lora_pair=1` and support GPU leases. Do not set these capabilities by hand.

## Placement

In a graph block, select its execution node. On the Train block select the primary GPU, second LoRA node and second GPU. Save and validate the draft. The same change is available through the CLI.

```sh
naim-cli training draft place DRAFT TRAIN --node gx10 --gpu 0 --peer ms-395-0 --peer-gpu /dev/dri/renderD128
naim-cli training validate DRAFT --revision REVISION
```

Use the registered names and device IDs. Use `--solo` to remove the second worker. The primary applies warm-up and the selected schedule. Linear decay is the default. The plateau scheduler uses the combined training loss at each update. The global batch size is twice the local microbatch size times the number of accumulation steps. The sampler uses full global batches from a seeded permutation. Set the run budget for two GPUs. The transfer limit is 512 MiB of FP32 trainable parameters per direction per optimizer step. With `training_config.lora_sync=true` on one GPU, the same optimization loop is available for comparison.

## Recovery

A broken connection triggers reconnect attempts for five minutes per exchange. The peer recomputes an uncommitted step with the same weights, sample order and seed. The primary commits each update once. There is no automatic transition to a smaller training group.

If the job ends, inspect both assignments. After both terminate, use **Resume from checkpoint** or `naim-cli training recover RUN TRAIN --action resume_checkpoint` when the primary has retained a complete checkpoint. Keep the primary and input versions unchanged. Recovery uses a new reservation. It checks adapter and optimizer files before loading. A new attempt without recovery starts from the base model.
