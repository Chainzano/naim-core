"""Check initialization routing without loading weights or running model math."""
import sys
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

from executors.hf_text import model


class TextInitializationTests(unittest.TestCase):
    def test_only_new_pretraining_constructs_random_weights(self):
        for method, weights_only, random in [
            ("pretrain", False, True), ("pretrain", True, False),
            ("sft_full", False, False), ("sft_full", True, False),
        ]:
            with self.subTest(method=method, weights_only=weights_only):
                loaded = Mock()
                loaded.parameters.return_value = [SimpleNamespace(device=SimpleNamespace(type="cuda"))]
                loaded.to.return_value = loaded
                factory = Mock()
                factory.from_config.return_value = loaded
                factory.from_pretrained.return_value = loaded
                config = Mock()
                modules = {"torch": SimpleNamespace(bfloat16="bf16", float32="fp32"),
                    "transformers": SimpleNamespace(AutoConfig=config, AutoModelForCausalLM=factory,
                                                     BitsAndBytesConfig=Mock())}
                with patch.dict(sys.modules, modules):
                    result = model("checked-model", method, {"precision": "bf16"}, weights_only=weights_only)
                self.assertIs(result, loaded)
                if random:
                    factory.from_config.assert_called_once_with(config.from_pretrained.return_value)
                    factory.from_pretrained.assert_not_called()
                    loaded.to.assert_called_once_with(device="cuda:0", dtype="bf16")
                else:
                    factory.from_config.assert_not_called()
                    config.from_pretrained.assert_not_called()
                    factory.from_pretrained.assert_called_once_with("checked-model", local_files_only=True,
                        trust_remote_code=False, dtype="bf16", device_map={"": 0})


if __name__ == "__main__":
    unittest.main()
