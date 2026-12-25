"""CogVideoX LoRA through the pinned public Diffusers training program."""
from group_optimizer import rank_seed
import importlib.util
import json
from pathlib import Path
import sys

from artifact_transfer import safe_relative
from executor_sdk import artifact, emit, request, result, stopped
from executors.framework_support import checked_input, cuda, evaluation, model_output, records
from framework_sources import DIFFUSERS_REVISION
from progress import atomic_json


def frame_indices(count, frames):
    import numpy as np
    if frames < 5 or (frames - 1) % 4:
        raise ValueError("CogVideoX requires a frame count of 4k + 1, with at least five frames")
    if count < frames:
        raise ValueError(f"a video has {count} frames; select at most that many input frames")
    return np.linspace(0, count - 1, frames, dtype="int64").tolist()


def caption(row):
    text = row["caption"]
    if not isinstance(text, str) or not text.strip():
        raise ValueError("each video needs a nonempty caption")
    return " ".join(text.split())


def decode(row, package, settings):
    import decord
    import numpy as np
    from PIL import Image, ImageOps
    media = row["video"]
    relative = media["path"] if isinstance(media, dict) else media
    path = Path(package["path"]) / safe_relative(relative)
    if path.is_symlink() or not path.resolve().is_relative_to(Path(package["path"]).resolve()):
        raise ValueError("video files must stay inside their dataset")
    reader = decord.VideoReader(str(path), ctx=decord.cpu(0), num_threads=1)
    batch = reader.get_batch(frame_indices(len(reader), settings["frames"]))
    batch = batch.asnumpy() if hasattr(batch, "asnumpy") else batch.numpy()
    output = []
    for frame in batch:
        if stopped(): raise InterruptedError("video preparation stopped")
        cropped = ImageOps.fit(Image.fromarray(frame), (settings["width"], settings["height"]),
                               method=Image.Resampling.BILINEAR)
        output.append(np.asarray(cropped))
    return np.stack(output)


def inputs(value):
    import imageio.v2 as imageio
    data = checked_input(value, "dataset")
    settings = value["parameters"]
    folder = Path(value["output_root"]) / "videos"; folder.mkdir()
    count = 0
    with (folder / "captions.txt").open("w", encoding="utf-8") as captions, (folder / "videos.txt").open("w") as paths:
        for row in records(data, "train"):
            frames = decode(row, data, settings)
            name = f"clip-{count:09d}.mp4"
            imageio.mimwrite(folder / name, frames, fps=settings["fps"], codec="libx264", quality=8, macro_block_size=None)
            captions.write(caption(row) + "\n"); paths.write(name + "\n")
            count += 1
            emit("metrics", phase="preparing-videos", prepared_rows=count)
    if not count: raise ValueError("video training needs a nonempty training split")
    # The upstream trainer eagerly decodes training clips before latent encoding.
    # Check its host-memory requirement before loading model weights.
    decoded_bytes = count * settings["frames"] * settings["width"] * settings["height"] * 3 * 4
    metadata = {"source_data_id": data["sha256"], "settings": settings, "rows": count,
                "estimated_training_host_bytes": decoded_bytes * 2 + 4 * 1024**3,
                "memory_estimate": "decoded_float32_clips_with_two_copy_allowance", "codec": "libx264"}
    atomic_json(folder / "dataset.json", metadata)
    return artifact("dataset", folder, format="cogvideox-videos-v1", splits={"train": count}, **metadata)


def upstream():
    spec = importlib.util.spec_from_file_location("naim_pinned_cogvideox", "/opt/naim/frameworks/diffusers/train_cogvideox_lora.py")
    module = importlib.util.module_from_spec(spec); spec.loader.exec_module(module)
    return module


def main():
    value = request()
    if value["operation"] == "video_inputs":
        result({"dataset": inputs(value)})
        return
    import torch
    from diffusers import CogVideoXPipeline
    source = checked_input(value, "model"); data = checked_input(value, "dataset")
    params = value["parameters"]; root = Path(value["output_root"])
    training = value["operation"] == "train"
    settings = params if training else json.loads((Path(source["path"]) / "training.json").read_text())["parameters"]
    dtype = torch.float16 if settings["precision"] == "fp16" else torch.bfloat16
    if training:
        from accelerate_checkpoint import AccelerateCheckpoint
        recovery = AccelerateCheckpoint(value)
        import psutil
        folder = Path(data["path"])
        prepared = json.loads((folder / "dataset.json").read_text())
        if any(prepared["settings"][key] != params[key] for key in ["frames", "height", "width", "fps"]):
            raise ValueError("prepare video inputs with the same dimensions and frame settings as training")
        if psutil.virtual_memory().available < prepared["estimated_training_host_bytes"]:
            raise ValueError("the public video trainer needs more free host RAM for these clips; reduce the frame size or use a node with more memory")
        cuda(value)
        trained = root / "trained"
        command = [sys.executable, "/opt/naim/frameworks/diffusers/train_cogvideox_lora.py",
            "--pretrained_model_name_or_path", source["path"], "--instance_data_root", str(folder),
            "--caption_column", "captions.txt", "--video_column", "videos.txt", "--output_dir", str(trained),
            "--height", str(params["height"]), "--width", str(params["width"]), "--max_num_frames", str(params["frames"]), "--fps", str(params["fps"]),
            "--video_reshape_mode", "center", "--train_batch_size", str(params["batch_size"]),
            "--max_train_steps", str(params["max_steps"]), "--learning_rate", str(params["learning_rate"]),
            "--rank", str(params["lora_rank"]), "--lora_alpha", str(params["lora_rank"]),
            "--gradient_accumulation_steps", str(params["gradient_accumulation_steps"]), "--gradient_checkpointing",
            "--checkpointing_steps", str(params["checkpoint_steps"]), "--checkpoints_total_limit", "2",
            "--seed", str(rank_seed(params["seed"])), "--mixed_precision", params["precision"], "--enable_slicing", "--enable_tiling",
            "--dataloader_num_workers", "0", "--report_to", "tensorboard", "--logging_dir", "logs"]
        resume_path = recovery.stage(trained)
        if resume_path: command.extend(["--resume_from_checkpoint", resume_path])
        from executors.upstream import run
        run(value, command, trained / "logs", fp16=params["precision"] == "fp16")
        checkpoint = recovery.output()
        pipeline = CogVideoXPipeline.from_pretrained(source["path"], local_files_only=True, torch_dtype=dtype).to("cuda:0")
        pipeline.load_lora_weights(trained, local_files_only=True)
        pipeline.fuse_lora(); pipeline.unload_lora_weights()
        target = root / "model"; pipeline.save_pretrained(target, safe_serialization=True)
        atomic_json(target / "training.json", {"parameters": params, "dataset_id": prepared["source_data_id"],
                    "base_model_id": source["sha256"], "framework_revision": DIFFUSERS_REVISION})
        outputs = {"model": model_output(value, target, "video_generation", "diffusers-cogvideox-v1", quantization="none", training_process_memory_measured=False)}
        if checkpoint: outputs["checkpoint"] = checkpoint
        result(outputs)
        return
    cuda(value)
    pipeline = CogVideoXPipeline.from_pretrained(source["path"], local_files_only=True, torch_dtype=dtype).to("cuda:0")
    pipeline.vae.enable_slicing(); pipeline.vae.enable_tiling()
    schedule = pipeline.scheduler
    generator = torch.Generator(device="cuda:0").manual_seed(params["seed"])
    helpers = upstream()
    count, total, first = 0, 0., None
    import numpy as np
    with torch.inference_mode():
        for row in records(data, params["split"]):
            if stopped(): raise InterruptedError("video evaluation stopped")
            prompt = caption(row)
            if first is None: first = prompt
            pixels = torch.from_numpy(np.asarray(decode(row, data, settings)).copy()).permute(3, 0, 1, 2).unsqueeze(0).to(device="cuda:0", dtype=dtype) / 127.5 - 1
            latent = pipeline.vae.encode(pixels).latent_dist.sample(generator=generator) * pipeline.vae.config.scaling_factor
            latent = latent.permute(0, 2, 1, 3, 4)
            noise = torch.randn(latent.shape, device="cuda:0", dtype=dtype, generator=generator)
            time = torch.randint(schedule.config.num_train_timesteps, (1,), device="cuda:0", generator=generator)
            context, _ = pipeline.encode_prompt(prompt, do_classifier_free_guidance=False, device="cuda:0",
                max_sequence_length=pipeline.transformer.config.max_text_seq_length)
            config = pipeline.transformer.config
            rotary = helpers.prepare_rotary_positional_embeddings(height=settings["height"], width=settings["width"],
                num_frames=latent.shape[1], vae_scale_factor_spatial=2 ** (len(pipeline.vae.config.block_out_channels) - 1),
                patch_size=config.patch_size, attention_head_dim=config.attention_head_dim, device=torch.device("cuda:0")) if config.use_rotary_positional_embeddings else None
            noisy = schedule.add_noise(latent, noise, time)
            output = pipeline.transformer(hidden_states=noisy, encoder_hidden_states=context, timestep=time, image_rotary_emb=rotary, return_dict=False)[0]
            prediction = schedule.get_velocity(output, noisy, time)
            weight = (1 / (1 - schedule.alphas_cumprod.to("cuda:0")[time])).reshape(-1, 1, 1, 1, 1)
            loss = (weight * (prediction.float() - latent.float()).square()).mean()
            if not torch.isfinite(loss): raise ValueError("video evaluation loss is not finite")
            total += loss.item(); count += 1
            emit("metrics", phase="video-evaluation", processed_rows=count, denoising_loss=total / count)
        if not count: raise ValueError("video checks need a nonempty held-out split")
        frames = pipeline(first, num_frames=settings["frames"], height=settings["height"], width=settings["width"],
            num_inference_steps=params["preview_steps"], generator=generator).frames[0]
    from diffusers.utils import export_to_video
    export_to_video(frames, str(root / "preview.mp4"), fps=settings["fps"])
    result({"report": evaluation(value, source, data, params["split"], {"denoising_loss": total / count, "rows": count,
                "quality_measure": "weighted_latent_reconstruction_loss"}, passed=True, load_verified=True),
            "preview": artifact("media", root / "preview.mp4", format="mp4", mime_type="video/mp4")})


if __name__ == "__main__":
    main()
