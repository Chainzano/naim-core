"""Stable Diffusion updates through pinned public Diffusers training scripts."""
from group_optimizer import rank_seed
import json
from pathlib import Path
import sys

from artifact_transfer import safe_relative
from executor_sdk import artifact, emit, request, result, stopped
from executors.framework_support import checked_input, cuda, evaluation, model_output, records
from framework_sources import DIFFUSERS_REVISION
from progress import atomic_json


def caption(row):
    text = row["caption"]
    if isinstance(text, list): text = text[0] if text else ""
    if not isinstance(text, str) or not text.strip(): raise ValueError("each image needs a nonempty caption")
    return text


def image(row, package, resolution):
    from PIL import Image, ImageOps
    value = row["image"]; relative = value["path"] if isinstance(value, dict) else value
    with Image.open(Path(package["path"]) / safe_relative(relative)) as opened:
        return ImageOps.fit(opened.convert("RGB"), (resolution, resolution), method=Image.Resampling.BILINEAR)


def imagefolder(value):
    data = checked_input(value, "dataset")
    root = Path(value["output_root"]); folder = root / "imagefolder"; folder.mkdir()
    count = 0
    with (folder / "metadata.jsonl").open("w", encoding="utf-8") as metadata:
        for index, row in enumerate(records(data, "train")):
            name = f"image-{index:09d}.png"
            image(row, data, value["parameters"]["resolution"]).save(folder / name)
            metadata.write(json.dumps({"file_name": name, "text": caption(row)}, ensure_ascii=False) + "\n")
            count += 1
            emit("metrics", phase="preparing-imagefolder", prepared_rows=count)
    if not count: raise ValueError("diffusion training needs a nonempty training split")
    atomic_json(folder / "dataset.json", {"source_data_id": data["sha256"], "resolution": value["parameters"]["resolution"], "rows": count})
    return artifact("dataset", folder, format="diffusers-imagefolder-v1", splits={"train": count}, source_data_id=data["sha256"])


def main():
    value = request()
    if value["operation"] == "imagefolder":
        result({"dataset": imagefolder(value)})
        return
    import numpy as np
    import torch
    from diffusers import DDPMScheduler, StableDiffusionPipeline
    cuda(value)
    source = checked_input(value, "model"); data = checked_input(value, "dataset")
    params = value["parameters"]; root = Path(value["output_root"])
    training = value["operation"] == "train"
    settings = params if training else json.loads((Path(source["path"]) / "training.json").read_text())["parameters"]
    if training:
        from accelerate_checkpoint import AccelerateCheckpoint
        recovery = AccelerateCheckpoint(value)
        folder = Path(data["path"])
        prepared = json.loads((folder / "dataset.json").read_text())
        if prepared["resolution"] != params["resolution"]:
            raise ValueError("prepare diffusion images with the same resolution as training")
        trained = root / "trained"
        script = "train_text_to_image_lora.py" if params["method"] == "lora" else "train_text_to_image.py"
        command = [sys.executable, "/opt/naim/frameworks/diffusers/" + script,
                   "--pretrained_model_name_or_path", source["path"], "--train_data_dir", str(folder),
                   "--output_dir", str(trained), "--image_column", "image", "--caption_column", "text",
                   "--resolution", str(params["resolution"]), "--center_crop", "--seed", str(rank_seed(params["seed"])),
                   "--train_batch_size", str(params["batch_size"]), "--max_train_steps", str(params["max_steps"]),
                   "--learning_rate", str(params["learning_rate"]), "--mixed_precision", "bf16",
                   "--gradient_accumulation_steps", str(params["gradient_accumulation_steps"]),
                   "--checkpointing_steps", str(params["checkpoint_steps"]), "--checkpoints_total_limit", "2",
                   "--report_to", "tensorboard", "--logging_dir", "logs", "--dataloader_num_workers", "0"]
        if params["method"] == "lora": command.extend(["--rank", str(params["lora_rank"])])
        resume_path = recovery.stage(trained)
        if resume_path: command.extend(["--resume_from_checkpoint", resume_path])
        from executors.upstream import run
        run(value, command, trained / "logs")
        checkpoint = recovery.output()
        if params["method"] == "lora":
            pipeline = StableDiffusionPipeline.from_pretrained(source["path"], local_files_only=True, torch_dtype=torch.bfloat16).to("cuda:0")
            pipeline.load_lora_weights(trained, local_files_only=True)
            pipeline.fuse_lora(); pipeline.unload_lora_weights()
        else:
            pipeline = StableDiffusionPipeline.from_pretrained(trained, local_files_only=True, torch_dtype=torch.bfloat16).to("cuda:0")
        target = root / "model"; pipeline.save_pretrained(target, safe_serialization=True)
        atomic_json(target / "training.json", {"parameters": params, "dataset_id": prepared["source_data_id"], "base_model_id": source["sha256"], "framework_revision": DIFFUSERS_REVISION})
        outputs = {"model": model_output(value, target, "image_generation", "diffusers-stable-diffusion-v1", quantization="none", training_process_memory_measured=False)}
        if checkpoint: outputs["checkpoint"] = checkpoint
        result(outputs)
    else:
        pipeline = StableDiffusionPipeline.from_pretrained(source["path"], local_files_only=True, torch_dtype=torch.bfloat16).to("cuda:0")
        schedule = DDPMScheduler.from_config(pipeline.scheduler.config)
        generator = torch.Generator(device="cuda:0").manual_seed(params["seed"])
        count, loss, first = 0, 0., None
        with torch.inference_mode():
            for row in records(data, params["split"]):
                if stopped(): raise InterruptedError("diffusion evaluation stopped")
                prompt = caption(row)
                if first is None: first = prompt
                pixels = torch.from_numpy(np.asarray(image(row, data, settings["resolution"]), dtype="float32").copy()).permute(2, 0, 1).unsqueeze(0).to(device="cuda:0", dtype=torch.bfloat16) / 127.5 - 1
                latents = pipeline.vae.encode(pixels).latent_dist.sample(generator=generator) * pipeline.vae.config.scaling_factor
                noise = torch.randn(latents.shape, generator=generator, device=latents.device, dtype=latents.dtype)
                time = torch.randint(schedule.config.num_train_timesteps, (1,), generator=generator, device="cuda:0")
                tokens = pipeline.tokenizer(prompt, padding="max_length", truncation=True, max_length=pipeline.tokenizer.model_max_length, return_tensors="pt")
                context = pipeline.text_encoder(tokens.input_ids.to("cuda:0"))[0]
                prediction = pipeline.unet(schedule.add_noise(latents, noise, time), time, context).sample
                if schedule.config.prediction_type == "epsilon": target = noise
                elif schedule.config.prediction_type == "v_prediction": target = schedule.get_velocity(latents, noise, time)
                else: raise ValueError("unsupported diffusion prediction target")
                measured = torch.nn.functional.mse_loss(prediction.float(), target.float())
                if not torch.isfinite(measured): raise ValueError("diffusion loss is not finite")
                loss += measured.item(); count += 1
                emit("metrics", phase="diffusion-evaluation", processed_rows=count, denoising_loss=loss / count)
            if not count: raise ValueError("diffusion checks need a nonempty held-out split")
            preview = pipeline(first, num_inference_steps=params["preview_steps"], generator=generator,
                               height=settings["resolution"], width=settings["resolution"]).images[0]
        preview.save(root / "preview.png")
        result({"report": evaluation(value, source, data, params["split"], {"denoising_loss": loss / count, "rows": count, "quality_measure": "noise_prediction_loss"}, passed=True, load_verified=True),
                "preview": artifact("media", root / "preview.png", format="png", mime_type="image/png")})


if __name__ == "__main__":
    main()
