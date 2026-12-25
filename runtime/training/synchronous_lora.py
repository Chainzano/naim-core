"""Synchronous data-parallel LoRA with a single optimizer and checkpoint writer."""
import hashlib
import json
import math
import random
import struct
import tempfile
from concurrent.futures import ThreadPoolExecutor
from contextlib import nullcontext
from pathlib import Path

from lora_channel import Channel
from progress import atomic_json


def fingerprint(root):
    root = Path(root)
    digest = hashlib.sha256()
    for path in sorted(root.rglob("*")) if root.is_dir() else [root]:
        if not path.is_file():
            continue
        if root.is_dir() and path.suffix not in {".json", ".safetensors", ".model", ".txt"}:
            continue
        digest.update(path.relative_to(root).as_posix().encode() + b"\0")
        with path.open("rb") as stream:
            digest.update(hashlib.file_digest(stream, "sha256").digest())
    return digest.hexdigest()


class Sampler:
    """The same seeded permutation on both hosts, split before accumulation."""

    def __init__(self, rows, seed, batch, world):
        if rows < batch * world or batch < 1:
            raise ValueError("need a full global batch for paired LoRA")
        self.rows, self.seed, self.batch, self.world = rows, seed, batch, world
        self.epoch = None
        self.steps = rows // (batch * world)

    def indices(self, step, rank):
        epoch, offset = divmod(step, self.steps)
        if epoch != self.epoch:
            self.order = list(range(self.rows))
            random.Random(self.seed + epoch).shuffle(self.order)
            self.epoch = epoch
        start = (offset * self.world + rank) * self.batch
        return self.order[start:start + self.batch]


def step_rate(schedule, rate, step, steps, warmup):
    if not 0 <= warmup <= steps:
        raise ValueError("warm-up must be within the LoRA training plan")
    if step < warmup:
        return rate * step / warmup
    fraction = (step - warmup) / max(1, steps - warmup)
    if schedule == "linear":
        return rate * (1 - fraction)
    if schedule == "cosine":
        return rate * 0.5 * (1 + math.cos(math.pi * fraction))
    if schedule in ("constant", "reduce_lr_on_plateau"):
        return rate
    raise ValueError("unknown LoRA learning rate schedule")


def checkpoint(root, model, optimizer, step, identity, tokenizer, plateau):
    from safetensors.torch import save_file

    path = root / f"checkpoint-{step}"
    temporary = Path(tempfile.mkdtemp(dir=root, prefix=f".checkpoint-{step}-"))
    model.save_pretrained(temporary)
    tokenizer.save_pretrained(temporary)
    state = optimizer.state_dict()
    save_file({f"{index}.{key}": tensor for index, values in state["state"].items()
               for key, tensor in values.items()}, temporary / "optimizer.safetensors")
    state = {"global_step": step, "identity": identity}
    if plateau is not None:
        state["plateau"] = plateau.state_dict()
        state["rate"] = optimizer.param_groups[0]["lr"]
    atomic_json(temporary / "trainer_state.json", state)
    atomic_json(temporary / "lora-state.json",
                {name: fingerprint(temporary / name) for name in
                 ("trainer_state.json", "optimizer.safetensors", "adapter_model.safetensors")})
    temporary.rename(path)


def resolve_checkpoint(root, config):
    selection = config.get("resume_from_checkpoint")
    if selection is True:
        previous = Path(config.get("previous_output_root") or root)
        choices = [p for p in previous.glob("checkpoint-*") if not p.is_symlink()
                   and p.name[11:].isdigit() and (p / "lora-state.json").is_file()]
        if not choices:
            raise ValueError("no complete LoRA checkpoint on the primary")
        return max(choices, key=lambda p: int(p.name[11:]))
    if isinstance(selection, str) and selection:
        return Path(selection)
    raise ValueError("select a LoRA checkpoint")


def restore(path, model, optimizer, identity, plateau):
    from peft import get_peft_model_state_dict, set_peft_model_state_dict
    from safetensors.torch import load_file

    hashes = json.loads((path / "lora-state.json").read_text())
    for name in ("trainer_state.json", "optimizer.safetensors", "adapter_model.safetensors"):
        if (path / name).is_symlink() or fingerprint(path / name) != hashes[name]:
            raise ValueError("LoRA checkpoint integrity mismatch")
    state = json.loads((path / "trainer_state.json").read_text())
    if state["identity"] != identity:
        raise ValueError("checkpoint model, data or LoRA settings differ")
    adapter = load_file(path / "adapter_model.safetensors")
    if adapter.keys() != get_peft_model_state_dict(model).keys():
        raise ValueError("LoRA checkpoint parameters differ")
    set_peft_model_state_dict(model, adapter)
    saved = load_file(path / "optimizer.safetensors")
    current = optimizer.state_dict()
    for index in current["param_groups"][0]["params"]:
        current["state"][index] = {key: saved[f"{index}.{key}"]
                                   for key in ("step", "exp_avg", "exp_avg_sq")}
    optimizer.load_state_dict(current)
    if plateau is not None:
        plateau.load_state_dict(state["plateau"])
        optimizer.param_groups[0]["lr"] = state["rate"]
    return int(state["global_step"])


def train(job, progress, model, tokenizer, dataset, text_field, lora):
    import torch
    from peft import get_peft_model
    from model_artifact import model_quantization, package_size

    config = job["training_config"]
    group = job.get("lora_group")
    if job["method"] != "sft_lora" or len(config["gpu_ids"]) != 1:
        raise ValueError("select one GPU per host for synchronous SFT LoRA")
    if config.get("lora_peer_node") and not group:
        raise ValueError("missing paired LoRA assignment")
    rank, world = (group["rank"], 2) if group else (0, 1)
    seed = int(config.get("seed", 42))
    micro = int(config.get("per_device_train_batch_size", 1))
    accumulation = int(config.get("gradient_accumulation_steps", 8))
    length = int(config.get("max_seq_length", 2048))
    rate = float(config.get("learning_rate", 2e-4))
    if min(micro, accumulation) < 1 or length < 2 or rate <= 0 or not math.isfinite(rate):
        raise ValueError("invalid synchronous LoRA settings")
    sampler = Sampler(len(dataset), seed, micro * accumulation, world)
    steps = int(config.get("max_steps", -1))
    if steps <= 0:
        steps = math.ceil(float(config.get("num_train_epochs", 1)) * sampler.steps)
    if steps < 1:
        raise ValueError("LoRA needs at least one optimizer step")
    schedule = config.get("lr_scheduler_type", "linear")
    warmup = int(config.get("warmup_steps", 0))
    step_rate(schedule, rate, 0, steps, warmup)
    torch.manual_seed(seed)
    model = get_peft_model(model, lora)
    model.config.use_cache = False
    model.train()
    named = [(name, p) for name, p in model.named_parameters() if p.requires_grad]
    params = [p for _, p in named]
    if not params or any(p.dtype != torch.float32 or not p.is_cuda for p in params):
        raise ValueError("LoRA parameters must be FP32 on the assigned GPU")
    size = 4 * sum(p.numel() for p in params)
    bf16 = bool(config.get("bf16", False))
    identity = [fingerprint(job["base_model_path"]), fingerprint(job["dataset_source"]),
                [[name, list(p.shape)] for name, p in named], seed, micro, accumulation,
                length, rate, bf16, world, lora.r, lora.lora_alpha, lora.lora_dropout,
                text_field, len(dataset), schedule, warmup, steps]
    root = progress.root
    channel = Channel(group, identity, size, progress) if group else None

    def stop():
        if progress.should_stop():
            raise InterruptedError("LoRA stopped by assignment control")

    def gradients(step, worker):
        stop()
        # A retry must reproduce dropout, ordering and the entire local gradient.
        torch.manual_seed(seed + step * world + worker)
        model.zero_grad(set_to_none=True)
        indices = sampler.indices(step, worker)
        loss_sum, tokens = 0.0, 0
        for offset in range(0, len(indices), micro):
            stop()
            texts = dataset[indices[offset:offset + micro]][text_field]
            batch = tokenizer(texts, padding=True, truncation=True, max_length=length,
                              return_tensors="pt").to("cuda")
            labels = batch.input_ids.masked_fill(batch.attention_mask == 0, -100)
            count = int((labels[:, 1:] != -100).sum())
            if not count:
                raise ValueError("LoRA batch has no prediction targets")
            with torch.autocast("cuda", dtype=torch.bfloat16, enabled=bf16):
                loss = model(**batch, labels=labels).loss.float() * count
            loss.backward()
            loss_sum += float(loss.detach())
            tokens += count
        flat = torch.cat([p.grad.detach().reshape(-1) for p in params])
        if not math.isfinite(loss_sum) or not torch.isfinite(flat).all():
            raise ValueError("non-finite LoRA gradient")
        return loss_sum, tokens, flat

    def worker(step, weights):
        if not 0 <= step < steps:
            raise ValueError("LoRA step exceeds plan")
        vector = torch.frombuffer(weights, dtype=torch.float32).cuda()
        with torch.no_grad():
            for p, values in zip(params, vector.split([p.numel() for p in params])):
                p.copy_(values.view_as(p))
        loss, count, flat = gradients(step, 1)
        progress.emit("metrics", step=step + 1, loss=loss / count)
        return struct.pack("!dQ", loss, count) + flat.cpu().numpy().tobytes()

    with channel or nullcontext(), ThreadPoolExecutor(max_workers=1) as pool:
        if rank:
            channel.serve(worker)
            progress.report("completed", world_size=world, step=steps, peer_only=True,
                            reconnects=channel.retries)
            return
        optimizer = torch.optim.AdamW(params, lr=rate, weight_decay=0.0, foreach=False)
        plateau = (torch.optim.lr_scheduler.ReduceLROnPlateau(optimizer)
                   if schedule == "reduce_lr_on_plateau" else None)
        start = 0
        resume = config.get("resume_from_checkpoint")
        if resume:
            start = restore(resolve_checkpoint(root, config), model, optimizer, identity, plateau)
            if not 0 < start <= steps:
                raise ValueError("checkpoint is outside the training plan")
        interval = int(config.get("save_steps", 100))
        for step in range(start, steps):
            stop()
            if channel:
                weights = torch.nn.utils.parameters_to_vector(params).detach().cpu().numpy().tobytes()
                pending = pool.submit(channel.request, step, weights)
            loss, count, flat = gradients(step, 0)
            if channel:
                reply = pending.result()
                other_loss, other_count = struct.unpack_from("!dQ", reply)
                if not math.isfinite(other_loss) or not 0 < other_count <= micro * accumulation * length:
                    raise ValueError("invalid peer token count or loss")
                loss += other_loss
                count += other_count
                flat.add_(torch.frombuffer(reply, dtype=torch.float32, offset=16).cuda())
            stop()
            flat.div_(count)
            for p, values in zip(params, flat.split([p.numel() for p in params])):
                p.grad.copy_(values.view_as(p))
            torch.nn.utils.clip_grad_norm_(params, 1.0, error_if_nonfinite=True)
            if plateau is None or step <= warmup:
                optimizer.param_groups[0]["lr"] = step_rate(schedule, rate, step, steps, warmup)
            actual_rate = optimizer.param_groups[0]["lr"]
            optimizer.step()
            if plateau is not None and step >= warmup:
                plateau.step(loss / count)
            progress.emit("metrics", step=step + 1, loss=loss / count, tokens=count,
                          learning_rate=actual_rate,
                          world_size=world, reconnects=channel.retries if channel else 0)
            if interval > 0 and (step + 1) % interval == 0:
                checkpoint(root, model, optimizer, step + 1, identity, tokenizer, plateau)
        if channel:
            # Commit the weights before the peer can exit. If the last receipt
            # is lost a new attempt can finalize without another optimizer step.
            if start < steps and (interval <= 0 or steps % interval):
                checkpoint(root, model, optimizer, steps, identity, tokenizer, plateau)
            channel.request(-1, b"")

    adapter = Path(job.get("adapter_artifact_path") or root / "adapter")
    model.save_pretrained(adapter)
    tokenizer.save_pretrained(adapter)
    progress.report("completed", adapter_artifact_path=str(adapter), step=steps,
                    model_size_bytes=package_size(adapter), quantization="none",
                    base_quantization=model_quantization(model), world_size=world,
                    reconnects=channel.retries if channel else 0)
