"""Install hash-checked public framework entrypoints when building an image."""
import argparse
import hashlib
from pathlib import Path
import urllib.request


DIFFUSERS_REVISION = "086bf9578c0f4acbc66e48cd1e7cc26befd9e10f"
DIFFUSERS_FILES = {
    "train_text_to_image.py": "24dfafb64965095dad2d777db2053e62e03cc965deec5cd4648545fb551d398f",
    "train_text_to_image_lora.py": "d9c42d59605d25dd8c71e671b0ce2f5c9c4f23676db97b8e2e2f47f99aa66a26",
}
VIDEO_FILES = {
    "train_cogvideox_lora.py": "1b8bcc546b6797fda53ac3645dbef2eac5459bc8de6864c18cf4755650ca2c59",
}

DIFFUSERS_RECOVERY_FILES = {
    "train_text_to_image.py": "55017318b0ec616da8ec8c1c8a0058bd51ba52c5efee5ffa0da38d17e6ccb911",
    "train_text_to_image_lora.py": "3f1745fc44306de365b6d264dc3891cecbf3eeb6b4e10a0834892ee66ec754a9",
    "train_cogvideox_lora.py": "0e2036e15c05ef762ceb7c4e60493ad4bc64c0778dff0605f047c6a573eaf73a",
}


CHRONOS_FILES = {
    "pipeline.py": "9fad1e4fb7251471463a40408a32d25d31b23b7afb88069911f095071b9b0599",
    "dataset.py": "90b34b05af99069972a33aa780019ab2fca7514e907b68921a2d5c9205584e0a",
    "trainer.py": "3868aaefd2477eb0d6a68b2b0c7309ad0f00d1d3b02fb8deb4f8f211afecbd88",
}
CHRONOS_PATCHED_PIPELINE = "ce52ad95837721f6b43cbee0f49f8815c061bb26e017f54dd686c72447a85c9a"


def diffusion_patch(source):
    replacements = [
        ("    accelerator = Accelerator(\n", "    from accelerate_checkpoint import AccelerateCheckpoint, should_save\n"
         "    from executor_sdk import stopped\n"
         "    from torchdata.stateful_dataloader import StatefulDataLoader\n"
         "    from torchdata.stateful_dataloader.sampler import RandomSampler\n"
         "    recovery = AccelerateCheckpoint.from_request()\n"
         "    accelerator = Accelerator(\n        dataloader_config=recovery.loader_configuration(),\n"),
        ("        shuffle=True,\n", "        sampler=RandomSampler(train_dataset, generator=torch.Generator().manual_seed(args.seed)),\n        generator=torch.Generator().manual_seed(args.seed),\n"),
        ("first_epoch = global_step // num_update_steps_per_epoch",
         "first_epoch = recovery.restore_position(os.path.join(args.output_dir, path), train_dataloader)"),
        ("global_step % args.checkpointing_steps == 0", "should_save(global_step, args)"),
        ("accelerator.save_state(save_path)", "accelerator.save_state(save_path)\n"
         "                        recovery.mark(save_path, accelerator, train_dataloader, epoch, global_step)"),
        ("if global_step >= args.max_train_steps:",
         "if global_step >= args.max_train_steps or (accelerator.sync_gradients and stopped()):"),
    ]
    for before, after in replacements:
        if source.count(before) != 1: raise ValueError("diffusion recovery patch no longer matches its pinned source")
        source = source.replace(before, after)
    loader = "train_dataloader = " + ("torch.utils.data.DataLoader(" if "train_dataloader = torch.utils.data.DataLoader(" in source else "DataLoader(")
    if source.count(loader) != 1: raise ValueError("diffusion data loader no longer matches its pinned source")
    source = source.replace(loader, "train_dataloader = StatefulDataLoader(")
    # Do not enter the next epoch or optional validation after a requested stop.
    before = "\n        if accelerator.is_main_process:\n            if args.validation_prompt"
    if source.count(before) != 1: raise ValueError("diffusion epoch boundary no longer matches its pinned source")
    source = source.replace(before, "\n        if stopped():\n            break\n" + before)
    return source


def chronos_pipeline_patch(source):
    replacements = [
        ("        disable_data_parallel: bool = True,\n        **extra_trainer_kwargs,",
         "        disable_data_parallel: bool = True,\n        resume_from_checkpoint: Path | str | None = None,\n        trainer_class=None,\n        dataset_class=None,\n        **extra_trainer_kwargs,"),
        ("        train_dataset = Chronos2Dataset(", "        train_dataset = (dataset_class or Chronos2Dataset)("),
        ("            eval_dataset = Chronos2Dataset(", "            eval_dataset = (dataset_class or Chronos2Dataset)("),
        ("        trainer = Chronos2Trainer(", "        trainer = (trainer_class or Chronos2Trainer)("),
        ("        trainer.train()", "        trainer.train(resume_from_checkpoint=resume_from_checkpoint)"),
    ]
    for before, after in replacements:
        if source.count(before) != 1: raise ValueError("Chronos resume API patch no longer matches its pinned source")
        source = source.replace(before, after)
    return source


def install_chronos():
    import importlib.metadata
    distribution = importlib.metadata.distribution("chronos-forecasting")
    for name, expected in CHRONOS_FILES.items():
        path = distribution.locate_file("chronos/chronos2/" + name)
        if hashlib.sha256(path.read_bytes()).hexdigest() != expected:
            raise ValueError("Chronos source checksum mismatch: " + name)
    pipeline = distribution.locate_file("chronos/chronos2/pipeline.py")
    patched = chronos_pipeline_patch(pipeline.read_text()).encode()
    if hashlib.sha256(patched).hexdigest() != CHRONOS_PATCHED_PIPELINE:
        raise ValueError("Chronos resume API patch checksum mismatch")
    pipeline.write_bytes(patched)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pack", required=True)
    pack = parser.parse_args().pack
    if pack == "forecasting":
        install_chronos()
        return
    if pack not in {"diffusion", "video"}: return
    target = Path("/opt/naim/frameworks/diffusers"); target.mkdir(parents=True, exist_ok=True)
    directory = "text_to_image" if pack == "diffusion" else "cogvideo"
    for name, expected in (DIFFUSERS_FILES if pack == "diffusion" else VIDEO_FILES).items():
        url = f"https://raw.githubusercontent.com/huggingface/diffusers/{DIFFUSERS_REVISION}/examples/{directory}/{name}"
        payload = urllib.request.urlopen(url, timeout=120).read()
        if hashlib.sha256(payload).hexdigest() != expected:
            raise ValueError("framework source checksum mismatch: " + name)
        patched = diffusion_patch(payload.decode()).encode()
        if hashlib.sha256(patched).hexdigest() != DIFFUSERS_RECOVERY_FILES[name]:
            raise ValueError("diffusion recovery patch checksum mismatch: " + name)
        (target / name).write_bytes(patched)


if __name__ == "__main__":
    main()
