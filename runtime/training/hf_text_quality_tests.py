"""Check text loss masks, split accounting and DPO plan defaults."""
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

from executors.framework_manifests import huggingface
from executors.framework_plans import with_saved_model_plans
from executors.hf_text import context_limit, dataset, preference_metrics, preference_rows, tokenize_sft


class TextQualityTests(unittest.TestCase):
    def test_limit_uses_model_tokenizer_and_optional_cap(self):
        token = SimpleNamespace(model_max_length=10**30)
        model = SimpleNamespace(get_text_config=lambda: SimpleNamespace(max_position_embeddings=2048))
        self.assertEqual(context_limit(model, token), 2048)
        token.model_max_length = 1024
        self.assertEqual(context_limit(model, token), 1024)
        self.assertEqual(context_limit(model, token, 512), 512)
        self.assertEqual(context_limit(model, token, 4096), 1024)
        token.model_max_length = 10**30
        model.get_text_config = lambda: SimpleNamespace()
        with self.assertRaisesRegex(ValueError, "set a token cap"):
            context_limit(model, token)

    def test_assistant_mask_and_truncated_targets(self):
        token = Mock(truncation_side="right")
        token.apply_chat_template.return_value = {"input_ids": [10, 11, 12, 13, 14],
                                                "assistant_masks": [0, 0, 0, 1, 1]}
        params = {"method": "sft_lora", "input_format": "messages"}
        row = {"messages": []}
        masked = tokenize_sft(row, params, token, 4)
        self.assertEqual(masked["labels"], [-100, -100, -100, 13])
        self.assertTrue(masked["truncated_targets"])
        self.assertFalse(masked["empty_targets"])
        self.assertTrue(tokenize_sft(row, params, token, 3)["empty_targets"])
        token.truncation_side = "left"
        left = tokenize_sft(row, params, token, 3)
        self.assertEqual(left["labels"], [-100, 13, 14])
        self.assertFalse(left["truncated_targets"])
        token.truncation_side = "right"
        full = tokenize_sft(row, {**params, "loss_scope": "all_tokens"}, token, 3)
        self.assertEqual(full["labels"], [-100, 11, 12])
        self.assertFalse(token.apply_chat_template.call_args.kwargs["return_assistant_tokens_mask"])

    def test_missing_template_blocks_fail_with_opt_out(self):
        try:
            import datasets
        except ModuleNotFoundError:
            self.skipTest("datasets is not installed")
        token = Mock()
        token.get_chat_template.return_value = "{{ messages }}"
        params = {"method": "sft_lora", "input_format": "messages"}
        with patch("executors.hf_text.records", return_value=[{"messages": []}]):
            with self.assertRaisesRegex(ValueError, "loss scope to all tokens"):
                dataset({}, "validation", params, token, 32)

    def test_preference_counts_already_dropped_and_unscorable_rows(self):
        try:
            from datasets import Dataset
        except ModuleNotFoundError:
            self.skipTest("datasets is not installed")
        data = Dataset.from_list([
            {"prompt_ids": [1], "chosen_ids": [2, 3], "rejected_ids": [3]},
            {"prompt_ids": [1], "chosen_ids": [], "rejected_ids": [3]},
        ])
        scored, stats = preference_rows(data, "test", 2, input_rows=3)
        self.assertEqual(len(scored), 1)
        self.assertEqual(stats, {"rows": 3, "scored_rows": 1, "truncated_rows": 2,
                                 "truncated_targets": 2, "empty_targets": 2})

    def test_dpo_metrics_weight_partial_last_batch_by_pair_count(self):
        class Rows(list):
            def select(self, indices):
                return Rows(self[index] for index in indices)

        trainer = SimpleNamespace(eval_dataset=Rows([1, 1, 0]), args=SimpleNamespace(per_device_eval_batch_size=2))
        def evaluate():
            mean = sum(trainer.eval_dataset) / len(trainer.eval_dataset)
            return {"eval_loss": 1 - mean, "eval_rewards/accuracies": mean, "eval_rewards/margins": mean / 2}
        trainer.evaluate = evaluate
        metrics = preference_metrics(trainer)
        self.assertEqual(metrics, {"eval_loss": 1 / 3, "pair_accuracy": 2 / 3, "pair_margin": 1 / 3})

    def test_dpo_variants_use_reference_and_preference_accuracy_defaults(self):
        text = with_saved_model_plans(huggingface("example.invalid/runtime@sha256:" + "a" * 64)[0])
        base = next(port for port in text["operations"][1]["inputs"] if port["key"] == "base_model")
        self.assertFalse(base["required"])
        for plan in text["plans"]:
            fields = plan["parameters"]["properties"]
            if plan["id"].startswith("dpo_"):
                self.assertEqual(fields["quality_metric"]["default"], "evaluation.pair_accuracy")
                self.assertEqual(fields["quality_operator"]["default"], "gte")
                self.assertEqual(fields["quality_target"]["default"], .55)
                self.assertIn({"source": "model-ready", "sourceHandle": "output", "target": "test",
                               "targetHandle": "base_model"}, plan["graph"]["edges"])
            else:
                self.assertEqual(fields["quality_metric"]["default"], "evaluation.eval_loss")


if __name__ == "__main__":
    unittest.main()
