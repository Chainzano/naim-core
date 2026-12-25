"""Registered framework methods with explicit input and output contracts."""
from executors.core_manifest import field, operation, port


def common():
    return {"profile_only": field("Resource profile only", "Mark this short run for resource measurement. Its checks cannot accept a model for automatic selection.", "boolean", default=False),
            "seed": field("Random seed", "Repeat sampling and initial random state.", "integer", default=42, minimum=0),
            "batch_size": field("Batch size", "Records processed in one model batch. Larger batches need more GPU memory.", "integer", default=4, minimum=1),
            "max_steps": field("Optimizer step limit", "Stop at this many updates or at the action time limit, whichever comes first.", "integer", default=100, minimum=1),
            "learning_rate": field("Learning rate", "Size of each parameter update. The search block can vary this value.", "number", default=.00005, exclusiveMinimum=0),
            "checkpoint_steps": field("Checkpoint interval", "Save a framework checkpoint after this many updates.", "integer", default=50, minimum=1)}


DPO_METRICS = [("pair_accuracy", "DPO reward accuracy", "maximize"),
               ("pair_margin", "DPO reward margin", "maximize")]


def pack(image, name, label, family, module, training, columns, model_format, gpu_memory, evaluation=None, dataset=True, required=None, version="8"):
    model = port("model", "model", "Model", "A verified base model or the trained model package.")
    data = port("dataset", "dataset", "Dataset", "Map source columns before this action.",
                formats=["naim-records-v1"], splits=["train", "validation", "test"],
                **({"columns": columns} if columns else {}))
    train_inputs = [model, data] if dataset else []
    if family == "tabular": train_inputs = [data]
    train = operation("train", "Train " + label, "Train on CUDA with explicit step and time limits. The final package includes its training settings.",
                      train_inputs, [port("model", "model", "Trained model", "The complete model package.", formats=[model_format])], training,
                      required=required,
                      category="train", gpu=True, entrypoint=["python3", "-m", module])
    if family in {"text", "embeddings", "vision", "tts", "multimodal"}:
        from training_checkpoint import FORMAT
        train["inputs"].append(port("checkpoint", "checkpoint", "Resume training",
            "Restore weights, optimizer, scheduler, random state and data position. Keep the original input versions and training settings. To start fresh optimization, connect an exported model to Model instead.",
            formats=[FORMAT], required=False))
        train["outputs"].append(port("checkpoint", "checkpoint", "Complete training checkpoint",
            "The last complete native training state. This is separate from the exported model weights.", formats=[FORMAT], required=False))
    if family in {"image_generation", "video_generation"}:
        from accelerate_checkpoint import FORMAT
        train["inputs"].append(port("checkpoint", "checkpoint", "Resume diffusion training",
            "Continue with saved optimizer, random state and data position. Keep the same model, data, runtime and settings. Use one GPU.",
            formats=[FORMAT], required=False))
        train["outputs"].append(port("checkpoint", "checkpoint", "Complete diffusion checkpoint",
            "Native Accelerate state, including its stateful data loader and mixed-precision scaler when required.",
            formats=[FORMAT], required=False))
    if family == "tabular":
        from tabular_checkpoint import FORMAT
        train["inputs"].append(port("checkpoint", "checkpoint", "Resume table training",
            "Continue from the saved tree round and native training state. Keep the same data, runtime and settings.",
            formats=[FORMAT], required=False))
        train["outputs"].append(port("checkpoint", "checkpoint", "Complete table checkpoint",
            "A native memory snapshot for recovery in the same runtime. The model export is for prediction.",
            formats=[FORMAT], required=False))
    if family == "time_series":
        from chronos_checkpoint import FORMAT
        train["inputs"].append(port("checkpoint", "checkpoint", "Resume forecast training",
            "Continue with the next training window and the saved optimizer. Keep the same model, data, runtime and settings.",
            formats=[FORMAT], required=False))
        train["outputs"].append(port("checkpoint", "checkpoint", "Complete forecast checkpoint",
            "Native Trainer state with the checked stateful data loader position.", formats=[FORMAT], required=False))
    if family == "reinforcement_learning":
        from ppo_checkpoint import FORMAT
        train["inputs"].append(port("model", "model", "Policy weights to start from",
            "Start new optimization from saved policy weights. The optimizer, step count and simulation are reset. Use the training checkpoint to continue the original run.",
            formats=[model_format], required=False))
        train["inputs"].append(port("checkpoint", "checkpoint", "Resume policy training",
            "Continue after the last complete policy update. Keep the simulation, collected transitions and random state. Complete recovery currently supports local CartPole environments. Other environments can start new optimization from policy weights.",
            formats=[FORMAT], required=False))
        train["outputs"].append(port("checkpoint", "checkpoint", "Complete PPO checkpoint",
            "The last complete optimizer update and environment state. A partial rollout does not replace it.",
            formats=[FORMAT], required=False))
    check_parameters = {"split": field("Evaluation split", "Use development for selection or the final independent test for acceptance.", enum=["validation", "test"], default="test"),
                        "batch_size": common()["batch_size"], "seed": common()["seed"], **(evaluation or {})}
    check_model = {**model, "formats": [model_format]}
    check_parameters["seed"]["default"] = 31415
    check_data = {**data, "splits": ["validation", "test"]}
    check = operation("evaluate", "Check " + label, "Load the exact saved package on CUDA and evaluate the complete selected split or episode set.",
                      [check_model, check_data] if dataset else [check_model],
                      [port("report", "report", "Model checks", "Complete measured quality and model loading results.")], check_parameters,
                      category="evaluate", gpu=True, entrypoint=["python3", "-m", module])
    measured = {
        "text": [("eval_loss", "Language loss", "minimize"), *DPO_METRICS],
        "embeddings": [("spearman", "Similarity agreement · Spearman", "maximize")],
        "vision": [("eval_accuracy", "Classification accuracy · fraction", "maximize")],
        "tts": [("eval_loss", "Speech target loss", "minimize")],
        "multimodal": [("eval_loss", "Answer likelihood loss", "minimize")],
        "tabular": [("accuracy", "Classification accuracy · fraction", "maximize"), ("rmse", "Regression error · RMSE", "minimize")],
        "time_series": [("mae", "Forecast error · MAE", "minimize"), ("rmse", "Forecast error · RMSE", "minimize")],
        "reinforcement_learning": [("mean_reward", "Mean episode reward", "maximize")],
        "image_generation": [("denoising_loss", "Held-out denoising loss", "minimize")],
        "video_generation": [("denoising_loss", "Held-out weighted latent loss", "minimize")],
    }[family]
    check["check_action"] = "evaluate"
    check["metrics"] = [{"key": key, "label": label, "direction": direction, "unit": ""} for key, label, direction in measured]
    for op in [train, check]:
        op["resources"].update(min_gpu_memory_mb=gpu_memory, min_host_memory_mb=4096, min_disk_mb=8192)
    manifest = {"schema_version": 1, "id": name, "version": version, "label": label,
            "description": "Framework methods for " + label + ". Registration does not establish that a model or method passed GPU acceptance.",
            "image": image, "families": [family], "operations": [train, check]}
    from executors.framework_plans import build, saved_dataset
    plan = build(manifest, dataset=dataset, base_model=family not in {"tabular", "reinforcement_learning"})
    manifest["plans"] = [plan, saved_dataset(plan)] if dataset else [plan]
    return manifest


def huggingface(image):
    params = common()
    params.update({"method": field("Training method", "Update all weights, add LoRA, use four-bit QLoRA, train from initial weights, or use preference pairs.",
                                   enum=["pretrain", "sft_full", "sft_lora", "sft_qlora", "dpo_full"], default="sft_lora"),
                   "precision": field("Compute precision", "BF16 reduces model memory. FP32 needs more memory.", enum=["bf16", "fp32"], default="bf16"),
                   "input_format": field("Language records", "Use text records or structured role messages. Preference training uses prompt, chosen and rejected columns.", enum=["text", "messages"], default="text"),
                   "max_tokens": field("Token limit per record", "Optional cap. If empty, use the smaller context limit of the model and tokenizer.", "integer", minimum=8),
                   "loss_scope": field("Chat SFT loss", "Use assistant tokens from the chat template, or explicitly include all tokens. This setting applies to message records in SFT.", enum=["assistant", "all_tokens"], default="assistant"),
                   "lora_rank": field("LoRA rank", "Number of low-rank adapter channels. A larger rank needs more memory.", "integer", default=8, minimum=1, maximum=1024),
                   "gradient_accumulation_steps": field("Gradient accumulation", "Number of batches combined for one optimizer update.", "integer", default=1, minimum=1)})
    text = pack(image, "naim-text", "Causal language models", "text", "executors.hf_text", params, [], "transformers-causal-lm-v1", 2048)
    text["operations"][1]["inputs"].append(port("base_model", "model", "Original DPO base model",
        "Connect the original base model when checking a DPO export. The check compares both completions with this reference.",
        required=False))
    from executors.framework_plans import dpo_plan, saved_dataset
    dpo = dpo_plan(text["plans"][0])
    for plan in text["plans"]:
        settings = plan["parameters"]["properties"]
        settings["training"]["properties"]["method"]["enum"].remove("dpo_full")
        settings["quality_metric"]["oneOf"] = [settings["quality_metric"]["oneOf"][0]]
        plan["parameters"]["allOf"] = plan["parameters"]["allOf"][:1]
    text["plans"].extend([dpo, saved_dataset(dpo)])
    embedding = pack(image, "naim-embeddings", "Sentence embeddings", "embeddings", "executors.embeddings", common(),
                     ["sentence1", "sentence2", "score"], "sentence-transformers-v1", 2048)
    vision = pack(image, "naim-vision", "Image classifiers", "vision", "executors.hf_vision",
                  {**common(), "num_classes": field("Class count", "Number of distinct target labels, starting at zero.", "integer", default=3, minimum=2)},
                  ["image", "label"], "transformers-image-classification-v1", 2048)
    tts = pack(image, "naim-tts", "SpeechT5 speech synthesis", "tts", "executors.hf_tts", common(),
               ["audio", "text"], "transformers-speecht5-v1", 4096, version="9")
    features = port("features", "cache", "Speaker features", "Complete X-vector features for this exact dataset.", formats=["speaker-xvectors-v1"])
    tts["operations"][0]["inputs"].extend([features, port("vocoder", "model", "Vocoder", "A SpeechT5 HiFi-GAN vocoder. It is included in the saved package.")])
    tts["operations"][1]["inputs"].append(features)
    tts["operations"][1]["outputs"].append(port("preview", "media", "Generated audio", "A complete synthesis sample from the loaded model and its saved vocoder.", formats=["wav"]))
    feature_op = operation("speaker_features", "Extract speaker features", "Compute normalized speaker X-vectors on CUDA. Save all train, development and test features with their dataset identity.",
        [port("model", "model", "Speaker encoder", "A Transformers audio X-vector model with the dimension required by SpeechT5."),
         port("dataset", "dataset", "Speech records", "Prepared audio assets and transcripts.", formats=["naim-records-v1"], columns=["audio", "text"], splits=["train", "validation", "test"])],
        [port("features", "cache", "Speaker features", "Versioned reusable conditioning vectors.", formats=["speaker-xvectors-v1"])],
        category="prepare", gpu=True, entrypoint=["python3", "-m", "executors.hf_tts"])
    tts["operations"].append(feature_op)
    from executors.framework_plans import build, saved_dataset
    tts_plan = build(tts, feature_stage="speaker_features", extra_models=[
        {"id": "speaker", "label": "Speaker encoder repository", "description": "A supported audio X-vector model. The default model produces 512-value speaker vectors.",
         "repository": "microsoft/wavlm-base-plus-sv", "targets": [("features", "model")]},
        {"id": "vocoder", "label": "Vocoder repository", "description": "A compatible SpeechT5 HiFi-GAN vocoder. Its files become part of the trained model package.",
         "repository": "microsoft/speecht5_hifigan", "targets": [("train", "vocoder")]}])
    tts["plans"] = [tts_plan, saved_dataset(tts_plan)]
    visual_params = {**common(), **{key: params[key] for key in ["precision", "lora_rank", "gradient_accumulation_steps"]},
        "method": field("Training method", "Update all visual-language weights, or use LoRA or four-bit QLoRA. The saved package contains full merged weights.", enum=["sft_full", "sft_lora", "sft_qlora"], default="sft_lora"),
        "question_tokens": field("Question token limit", "Truncate question text before the image and text sequence is assembled. Image tokens remain complete.", "integer", minimum=1, default=256),
        "answer_tokens": field("Answer token limit", "Use this text limit for both training and held-out answer likelihood checks.", "integer", minimum=1, default=128),
        "min_image_pixels": field("Minimum image area", "Minimum area used by a compatible visual processor, in pixels. Larger images need more GPU memory.", "integer", minimum=784, default=3136),
        "max_image_pixels": field("Maximum image area", "Maximum area used by a compatible visual processor, in pixels. This limits the image token count.", "integer", minimum=784, default=262144)}
    multimodal = pack(image, "naim-multimodal", "Visual question answering", "multimodal", "executors.hf_multimodal", visual_params,
                      ["image", "question", "answer"], "transformers-image-text-v1", 8192)
    return [text, embedding, vision, tts, multimodal]


def tabular(image):
    params = common()
    params.pop("batch_size")
    params.update({"feature_columns": field("Feature columns", "Select numeric input columns. Do not include the target label.", "array", items={"type": "string", "minLength": 1}, minItems=1, uniqueItems=True),
                   "label_column": field("Target column", "The numeric class or regression target.", default="label"),
                   "label_offset": field("Label offset", "Subtract this value from class labels so the first class is zero.", "integer", default=0),
                   "task": field("Task", "Choose class prediction or numeric regression.", enum=["classification", "regression"], default="classification"),
                   "num_classes": field("Class count", "Number of distinct classes after the label offset.", "integer", default=2, minimum=2),
                   "max_depth": field("Tree depth", "Maximum depth of each learned tree.", "integer", default=6, minimum=1, maximum=32)})
    value = pack(image, "naim-tabular", "Numeric tables", "tabular", "executors.tabular", params, [], "xgboost-v1", 2048, required=["feature_columns"])
    return value


def reinforcement(image):
    params = common()
    params["max_steps"]["description"] = "Maximum environment transitions. Use a multiple of the rollout length. Policy optimization occurs after each complete rollout."
    params["max_steps"]["default"] = 4096
    params["checkpoint_steps"]["description"] = "Save a policy checkpoint after this many environment transitions."
    params.update({"environment": field("Gymnasium environment", "An environment installed in this runtime. The policy runs on CUDA; environment simulation can use the CPU.", default="CartPole-v1"),
                   "rollout_steps": field("Rollout length", "Transitions collected before each policy update. The batch size must divide this length.", "integer", default=128, minimum=2),
                   "log_steps": field("Progress interval", "Number of environment transitions between progress reports.", "integer", default=64, minimum=1)})
    return pack(image, "naim-reinforcement", "PPO policies", "reinforcement_learning", "executors.reinforcement", params, [], "stable-baselines3-ppo-v1", 1024,
                evaluation={"episodes": field("Independent test episodes", "Complete this many episodes with separate evaluation seeds.", "integer", default=10, minimum=1)}, dataset=False)


def forecasting(image):
    params = {**common(),
              "method": field("Fine-tuning method", "Update the full forecast model or its LoRA parameters. Both methods perform weight updates.", enum=["full", "lora"], default="lora"),
              "frequency": field("Time frequency", "Pandas frequency, such as h for hourly data. All series must have this regular interval.", default="h", minLength=1),
              "prediction_length": field("Forecast horizon", "Number of future time points per forecast window. Final checks cover every held-out target in chronological windows.", "integer", default=24, minimum=1),
              "context_length": field("History length", "Maximum past points supplied to the forecast model.", "integer", default=512, minimum=16)}
    return pack(image, "naim-forecasting", "Chronos-2 forecasts", "time_series", "executors.forecasting", params,
                ["item_id", "timestamp", "target"], "chronos2-v1", 4096)


def diffusion(image):
    params = {**common(),
              "method": field("Training method", "Train the full Stable Diffusion denoiser or LoRA parameters with the official Diffusers training program.", enum=["full", "lora"], default="lora"),
              "resolution": field("Image side length", "Square image size used for training and complete held-out denoising checks. Use a multiple of eight.", "integer", minimum=64, maximum=2048, multipleOf=8, default=256),
              "lora_rank": field("LoRA rank", "Number of adapter channels. Full updates ignore this field.", "integer", minimum=1, maximum=1024, default=8),
              "gradient_accumulation_steps": field("Gradient accumulation", "Number of batches combined for one optimizer update.", "integer", minimum=1, default=1)}
    value = pack(image, "naim-diffusion", "Stable Diffusion images", "image_generation", "executors.diffusion", params,
                 ["image", "caption"], "diffusers-stable-diffusion-v1", 4096, version="11",
                 evaluation={"preview_steps": field("Preview denoising steps", "Inference steps for a saved preview. Held-out quality is measured separately as noise prediction loss.", "integer", minimum=1, maximum=1000, default=20)})
    value["operations"][0]["resources"].update(min_disk_mb=32768, min_host_memory_mb=8192)
    value["operations"][0]["inputs"][1] = port("dataset", "dataset", "Prepared image folder", "Images and captions prepared by the CPU input block.", formats=["diffusers-imagefolder-v1"], splits=["train"])
    value["operations"][1]["outputs"].append(port("preview", "media", "Generated preview", "An image generated by the saved complete pipeline.", formats=["png"]))
    prepare = operation("imagefolder", "Prepare diffusion image inputs", "Decode, crop and verify training images on the CPU before GPU allocation.",
        [port("dataset", "dataset", "Prepared records", "Mapped image assets and captions.", formats=["naim-records-v1"], columns=["image", "caption"], splits=["train"])],
        [port("dataset", "dataset", "Image folder", "Checked local training images and captions.", formats=["diffusers-imagefolder-v1"])],
        {"resolution": params["resolution"]}, category="prepare", entrypoint=["python3", "-m", "executors.diffusion"])
    value["operations"].append(prepare)
    from executors.framework_plans import prepared_training_inputs
    value["plans"] = prepared_training_inputs(value, "imagefolder", "image-inputs", ["resolution"])
    return value


def video(image):
    params = {**common(),
        "precision": field("Compute precision", "Use the model's supported precision. CogVideoX-2b uses FP16; other compatible checkpoints can use BF16.", enum=["fp16", "bf16"], default="fp16"),
        "frames": field("Frames per clip", "Sample this many frames across each full clip. Use 4k + 1, such as 9, 17 or 49. Every clip must contain enough frames.", "integer", minimum=5, maximum=257, default=17),
        "height": field("Frame height", "Crop each frame to this height before GPU allocation. Use a multiple of sixteen.", "integer", minimum=64, maximum=2048, multipleOf=16, default=256),
        "width": field("Frame width", "Crop each frame to this width before GPU allocation. Use a multiple of sixteen.", "integer", minimum=64, maximum=2048, multipleOf=16, default=256),
        "fps": field("Prepared clip frame rate", "Playback rate of the normalized training clips and saved preview. Input frames are sampled across the full source clip.", "integer", minimum=1, maximum=120, default=8),
        "lora_rank": field("LoRA rank", "Number of low-rank adapter channels. The final model contains merged full weights.", "integer", minimum=1, maximum=1024, default=8),
        "gradient_accumulation_steps": field("Gradient accumulation", "Batches combined for each optimizer update.", "integer", minimum=1, default=1)}
    params["batch_size"]["default"] = 1
    value = pack(image, "naim-video", "CogVideoX video LoRA", "video_generation", "executors.video", params,
        ["video", "caption"], "diffusers-cogvideox-v1", 12288, version="10",
        evaluation={"preview_steps": field("Preview denoising steps", "Inference steps for one saved preview. Quality checks cover every held-out clip with the stated latent loss, not human video quality.", "integer", minimum=1, maximum=1000, default=20)})
    value["operations"][0]["resources"].update(min_disk_mb=65536, min_host_memory_mb=8192)
    value["operations"][0]["inputs"][1] = port("dataset", "dataset", "Prepared videos", "Normalized training clips and captions. The public trainer's host-memory estimate is checked before model loading.", formats=["cogvideox-videos-v1"], splits=["train"])
    value["operations"][1]["outputs"].append(port("preview", "media", "Generated video", "A video from the complete saved pipeline.", formats=["mp4"]))
    value["operations"].append(operation("video_inputs", "Prepare video clips", "Decode all training clips, sample frames, crop on the CPU and estimate the public trainer's host-memory needs.",
        [port("dataset", "dataset", "Prepared records", "Mapped video paths and captions.", formats=["naim-records-v1"], columns=["video", "caption"], splits=["train"])],
        [port("dataset", "dataset", "Normalized clips", "Checked videos and their exact preparation settings.", formats=["cogvideox-videos-v1"])],
        {key: params[key] for key in ["frames", "height", "width", "fps"]}, category="prepare", entrypoint=["python3", "-m", "executors.video"]))
    from executors.framework_plans import prepared_training_inputs
    value["plans"] = prepared_training_inputs(value, "video_inputs", "video-inputs", ["frames", "height", "width", "fps"])
    return value
