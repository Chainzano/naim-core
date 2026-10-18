"""Native Chronos Trainer recovery with a stateful random-window data loader."""
import json
from pathlib import Path

from progress import atomic_json
from training_checkpoint import TrainerCheckpoint, trainer_state

FORMAT = "chronos2-trainer-state-v2"


class ChronosCheckpoint(TrainerCheckpoint):
    def __init__(self, value):
        self.trainer = None
        super().__init__(value, "transformers-chronos2", FORMAT)
        if self.resume_path: self.check_position(Path(self.resume_path))

    def check_position(self, root):
        position = json.loads((root / "data-position.json").read_text())
        step = trainer_state(root, len(self.value["resources"]["gpu_ids"]))
        if (position.get("schema_version") != 1 or position.get("batches") != step or
            not (root / "dataloader.pt").is_file()):
            raise ValueError("Chronos recovery needs the complete saved random-window position")

    def mark(self, path, scaler_required=False):
        self.check_position(Path(path))
        super().mark(path, scaler_required)


def components(value, recovery):
    import numpy as np
    import torch
    from chronos.chronos2.dataset import Chronos2Dataset
    from chronos.chronos2.trainer import Chronos2Trainer
    from torchdata.stateful_dataloader import StatefulDataLoader

    class StatefulDataset(Chronos2Dataset):
        def __init__(self, *args, **kwargs):
            super().__init__(*args, **kwargs)
            self.random_state = np.random.RandomState(value["parameters"]["seed"]).get_state()
            self.batches = 0

        def state_dict(self):
            return {"schema_version": 1, "random_state": self.random_state, "batches": self.batches}

        def load_state_dict(self, state):
            if state.get("schema_version") != 1: raise ValueError("unsupported Chronos data state")
            self.random_state, self.batches = state["random_state"], state["batches"]

        def __iter__(self):
            native = super().__iter__()
            while True:
                ambient = np.random.get_state()
                np.random.set_state(self.random_state)
                try:
                    batch = next(native)
                    self.random_state = np.random.get_state()
                except StopIteration:
                    return
                finally:
                    np.random.set_state(ambient)
                self.batches += 1
                yield batch

    class StatefulTrainer(Chronos2Trainer):
        def __init__(self, *args, **kwargs):
            super().__init__(*args, **kwargs)
            recovery.trainer = self
            if self.args.dataloader_num_workers != 0 or self.args.gradient_accumulation_steps != 1:
                raise ValueError("Chronos complete recovery requires one loader thread and one batch per update")

        def get_train_dataloader(self):
            generator = torch.Generator().manual_seed(value["parameters"]["seed"])
            self._naim_loader = StatefulDataLoader(self.train_dataset, batch_size=None,
                num_workers=0, pin_memory=self.args.dataloader_pin_memory, generator=generator)
            return self._naim_loader

        def _load_optimizer_and_scheduler(self, checkpoint):
            super()._load_optimizer_and_scheduler(checkpoint)
            if checkpoint is not None:
                self._naim_loader.load_state_dict(torch.load(Path(checkpoint) / "dataloader.pt",
                                                            map_location="cpu", weights_only=False))

        def _save_checkpoint(self, model, trial):
            super()._save_checkpoint(model, trial)
            root = Path(self.args.output_dir) / ("checkpoint-" + str(self.state.global_step))
            torch.save(self._naim_loader.state_dict(), root / "dataloader.pt")
            atomic_json(root / "data-position.json", {"schema_version": 1,
                "batches": self.train_dataset.batches})

    return StatefulDataset, StatefulTrainer
