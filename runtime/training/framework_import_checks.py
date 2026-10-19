"""Check actual optional library implementations without allocating a GPU."""
import argparse
import importlib
from pathlib import Path
import subprocess
import sys
import unittest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pack", choices=["hf", "tabular", "reinforcement", "forecasting", "diffusion", "video"], required=True)
    pack = parser.parse_args().pack
    import torch
    if torch.cuda.is_available():
        raise ValueError("framework import checks must not expose CUDA devices")
    tests = []
    if pack == "hf":
        from framework_compiler_check import check_compiler
        check_compiler()
        import PIL
        import torchvision
        from sentence_transformers import SentenceTransformerTrainer
        from sentence_transformers.sentence_transformer.losses import CoSENTLoss
        from transformers import AutoImageProcessor
        from transformers.models.speecht5.processing_speecht5 import SpeechT5Processor
        from transformers.models.speecht5.modeling_speecht5 import SpeechT5ForTextToSpeech, SpeechT5HifiGan
        from transformers.models.wavlm.modeling_wavlm import WavLMForXVector
        from transformers.models.vit.modeling_vit import ViTForImageClassification
        from transformers.models.qwen2_5_vl.modeling_qwen2_5_vl import Qwen2_5_VLForConditionalGeneration
        from trl import DPOTrainer, SFTTrainer
        from trl.trainer.sft_trainer import DataCollatorForVisionLanguageModeling
        tests = ["multimodal_data_tests", "tts_data_tests"]
    elif pack == "tabular":
        import cupy
        import xgboost
        if not xgboost.build_info()["USE_CUDA"]:
            raise ValueError("the XGBoost library does not contain CUDA support")
        tests = ["tabular_checkpoint_tests"]
    elif pack == "reinforcement":
        import gymnasium
        from stable_baselines3 import PPO
        tests = ["ppo_checkpoint_tests"]
    elif pack == "forecasting":
        from chronos import Chronos2Pipeline
        import hashlib
        import inspect
        import chronos.chronos2.pipeline as chronos_pipeline
        import chronos.chronos2.dataset as chronos_dataset
        import chronos.chronos2.trainer as chronos_trainer
        from framework_sources import CHRONOS_FILES, CHRONOS_PATCHED_PIPELINE
        for module, expected in [(chronos_pipeline, CHRONOS_PATCHED_PIPELINE),
                                 (chronos_dataset, CHRONOS_FILES["dataset.py"]),
                                 (chronos_trainer, CHRONOS_FILES["trainer.py"])]:
            if hashlib.sha256(Path(inspect.getfile(module)).read_bytes()).hexdigest() != expected:
                raise ValueError("the checked native Chronos implementation changed")
        tests = ["forecasting_data_tests", "chronos_checkpoint_tests"]
    else:
        import hashlib
        from diffusers import StableDiffusionPipeline, DDPMScheduler
        from framework_sources import DIFFUSERS_FILES, VIDEO_FILES, DIFFUSERS_RECOVERY_FILES
        if pack == "video":
            import decord
            import imageio_ffmpeg
            from diffusers import AutoencoderKLCogVideoX, CogVideoXPipeline, CogVideoXTransformer3DModel
        for name in (DIFFUSERS_FILES if pack == "diffusion" else VIDEO_FILES):
            path = Path("/opt/naim/frameworks/diffusers") / name
            if hashlib.sha256(path.read_bytes()).hexdigest() != DIFFUSERS_RECOVERY_FILES[name]:
                raise ValueError("the installed training program changed")
            subprocess.run([sys.executable, str(path), "--help"], check=True, stdout=subprocess.DEVNULL)
        tests = ["multimodal_data_tests", "upstream_progress_tests"] if pack == "diffusion" else ["video_data_tests", "upstream_progress_tests"]
        tests.append("accelerate_checkpoint_tests")
    suite = unittest.TestSuite(unittest.defaultTestLoader.loadTestsFromModule(importlib.import_module(name)) for name in tests)
    if not unittest.TextTestRunner(verbosity=1).run(suite).wasSuccessful():
        raise SystemExit(1)
    print("Framework import and data checks passed:", pack)


if __name__ == "__main__":
    main()
