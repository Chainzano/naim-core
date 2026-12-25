"""Isolated entrypoint for optimizer-level training groups."""
from contextlib import contextmanager, nullcontext
import os

from torch.amp import GradScaler

from group_optimizer import current, entry


class GroupGradScaler(GradScaler):
    def step(self, optimizer, *args, **kwargs):
        # The pinned FP16 video trainer uses standard AdamW. Fused optimizers
        # can skip an update inside their kernel, after the scaler check.
        if getattr(optimizer, "_step_supports_amp_scaling", False):
            raise ValueError("joint FP16 training requires a non-fused optimizer")
        return super().step(optimizer, *args, **kwargs)

    def _maybe_opt_step(self, optimizer, optimizer_state, *args, **kwargs):
        found_inf = optimizer_state["found_inf_per_device"].values()
        local_overflow = any(flag.item() for flag in found_inf)
        overflow = current().channel.reduce("fp16-overflow", bytes([local_overflow]), max)
        if overflow[0] and not local_overflow:
            # Let PyTorch skip the update and lower the scale on every rank.
            for flag in found_inf:
                flag.fill_(1)
        return super()._maybe_opt_step(optimizer, optimizer_state, *args, **kwargs)


@contextmanager
def shared_accelerate_scaler():
    from accelerate import accelerator
    original = accelerator.get_grad_scaler

    def get_scaler(distributed_type, **kwargs):
        if distributed_type != accelerator.DistributedType.NO:
            raise ValueError("joint FP16 training requires one isolated device per process")
        return GroupGradScaler("cuda", **kwargs)

    accelerator.get_grad_scaler = get_scaler
    try:
        yield
    finally:
        accelerator.get_grad_scaler = original


if __name__ == "__main__":
    shared_fp16 = (os.environ.get("NAIM_GROUP_DIGEST")
                   and os.environ.get("NAIM_GROUP_ACCELERATE_FP16") == "1")
    with shared_accelerate_scaler() if shared_fp16 else nullcontext():
        entry()
