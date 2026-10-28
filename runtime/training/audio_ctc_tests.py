"""Exercise CTC gradients, frozen weights, masking, and control without a model download."""
import json
import tempfile
from pathlib import Path
from types import SimpleNamespace

import torch
from torch import nn
from safetensors.torch import save_file

from audio_ctc import CTCReader, TemporalReader, Vocabulary, build_training_arguments, load_manifest, normalize
from progress import Progress, atomic_json
from speech_punctuation import labelled_words


class Encoder(nn.Module):
    def __init__(self):
        super().__init__()
        self.config = SimpleNamespace(output_proj_dims=8)
        self.linear = nn.Linear(8, 8)

    def forward(self, input_features, attention_mask, return_dict=True):
        return SimpleNamespace(last_hidden_state=self.linear(input_features), attention_mask=attention_mask)


def check_reader(decoder, root):
    torch.manual_seed(42)
    encoder = Encoder().requires_grad_(False)
    before = {name: value.clone() for name, value in encoder.state_dict().items()}
    vocabulary = SimpleNamespace(decoder=decoder, size=4, root=root)
    if decoder == "word_embeddings":
        save_file({"prototypes": torch.nn.functional.normalize(torch.randn(3, 8), dim=-1).to(torch.bfloat16)}, str(root / "prototypes.safetensors"))
    model = CTCReader(encoder, vocabulary, {"reader_hidden_size": 16}).train()
    optimizer = torch.optim.AdamW([value for value in model.parameters() if value.requires_grad], lr=0.03)
    inputs = {"input_features": torch.randn(2, 16, 8), "input_features_mask": torch.ones(2, 16, dtype=torch.bool),
              "labels": torch.tensor([[2, 3], [3, -100]])}
    if decoder == "word_embeddings":
        captured = []
        hook = model.head.register_forward_hook(lambda _module, _inputs, value: captured.append(value.detach()))
        with torch.autocast("cpu", dtype=torch.bfloat16):
            logits = model(**inputs)["logits"]
            # Preserve the previous FP32-dictionary formula under mixed precision.
            reference = torch.nn.functional.normalize(captured[-1], dim=-1) @ model.prototypes.float().T
            reference = reference * model.log_scale.exp().clamp(max=100)
        hook.remove()
        assert torch.equal(logits[..., 1:], reference), "dictionary cast removal must preserve mixed-precision logits"
    initial = model(**inputs)["loss"].item()
    for _ in range(25):
        optimizer.zero_grad()
        loss = model(**inputs)["loss"]
        loss.backward()
        assert all(torch.isfinite(value.grad).all() for value in model.parameters() if value.grad is not None)
        optimizer.step()
    assert loss.item() < initial, (decoder, initial, loss.item())
    assert all(torch.equal(before[name], value) for name, value in encoder.state_dict().items())
    assert all(value.grad is None for value in encoder.parameters())
    inputs["input_features_mask"] = torch.zeros(2, 16, dtype=torch.bool)
    try:
        model(**inputs)
    except ValueError as error:
        assert "frames" in str(error)
    else:
        raise AssertionError("impossible CTC alignment must fail")


def main():
    torch.set_num_threads(1)
    with tempfile.TemporaryDirectory(prefix="naim-ctc-") as directory:
        root = Path(directory)
        arguments = build_training_arguments({"warmup_steps": 0.03,
            "lr_scheduler_type": "reduce_lr_on_plateau", "lr_scheduler_kwargs": {"patience": 2}},
            root / "arguments", torch.device("cpu"), True)
        assert arguments.get_warmup_steps(1000) == 30
        assert arguments.ddp_broadcast_buffers is False and arguments.use_cpu
        from transformers import Trainer
        deferred = build_training_arguments({"checkpoint_selection": "post_calibration",
            "save_steps": 1, "max_steps": 2, "warmup_steps": 0},
            root / "deferred", torch.device("cpu"), True)
        assert deferred.eval_strategy.value == "no" and not deferred.load_best_model_at_end
        class SmallModel(nn.Module):
            def __init__(self):
                super().__init__()
                self.weight = nn.Parameter(torch.tensor(1.0))
            def forward(self, features, labels):
                return {"loss": ((features * self.weight - labels) ** 2).mean()}
        class UnusedEvaluation(torch.utils.data.Dataset):
            def __len__(self): return 2
            def __getitem__(self, index):
                raise AssertionError("Post-calibration must not run inline evaluation.")
        trainer = Trainer(model=SmallModel(), args=deferred,
            train_dataset=[{"features": torch.tensor([1.0]), "labels": torch.tensor([0.0])}] * 4,
            eval_dataset=UnusedEvaluation())
        trainer.train()
        assert trainer.state.global_step == 2
        assert (root / "deferred/checkpoint-1/optimizer.pt").is_file()
        assert (root / "deferred/checkpoint-2/trainer_state.json").is_file()
        for decoder in ["subword", "word_embeddings"]:
            check_reader(decoder, root)
        from unittest.mock import Mock, patch
        from audio_ctc import build_vocabulary
        from safetensors.torch import load_file
        original = root / "original"; original.mkdir()
        atomic_json(original / "words.json", ["<unk>", "tea"])
        vectors = torch.nn.functional.normalize(torch.randn(2, 8), dim=-1).to(torch.bfloat16)
        save_file({"prototypes": vectors}, str(original / "prototypes.safetensors"))
        dictionary = root / "extended-words.json"; atomic_json(dictionary, ["<unk>", "tea", "чай"])
        target = root / "extended"
        (original / "punctuation").mkdir()
        from speech_dataset import digest
        atomic_json(original / "punctuation/config.json", {"vocabulary_sha256":digest(original / "words.json")})
        (original / "punctuation/head.safetensors").write_bytes(b"old punctuation")
        import shutil
        shutil.copytree(original, target)
        tokenizer = Mock(return_value=SimpleNamespace())
        class Tokens(dict):
            attention_mask = torch.ones(1, 2)
            def to(self, device): return self
        tokenizer.return_value = Tokens(input_ids=torch.ones(1, 2, dtype=torch.long))
        text_model = Mock(); text_model.to.return_value = text_model; text_model.eval.return_value = text_model
        text_model.return_value = SimpleNamespace(last_hidden_state=torch.ones(1, 2, 8))
        with patch("transformers.AutoConfig.from_pretrained", return_value=SimpleNamespace()), patch("transformers.AutoModel.from_pretrained", return_value=text_model), patch("transformers.AutoTokenizer.from_pretrained", return_value=tokenizer):
            built = build_vocabulary("unused", [], target, {"decoder":"word_embeddings", "word_vocabulary_source":str(dictionary)}, torch.device("cpu"), existing_root=original)
            assert built.encode("tea чай") == [2, 3]
            assert torch.equal(load_file(str(target / "prototypes.safetensors"))["prototypes"][:2], vectors)
            assert not (target / "punctuation").exists()
            assert (original / "punctuation/head.safetensors").read_bytes() == b"old punctuation"
            assert json.loads((target / "provenance/punctuation-invalidation.json").read_text())["requires_training"]
            tokenizer.assert_called_once_with(["чай"], padding=True, return_tensors="pt")
            atomic_json(dictionary, ["<unk>", "чай", "tea"])
            try:
                build_vocabulary("unused", [], target, {"decoder":"word_embeddings", "word_vocabulary_source":str(dictionary)}, torch.device("cpu"), existing_root=original)
            except ValueError as error:
                assert "word ID" in str(error)
            else:
                raise AssertionError("dictionary extension must refuse reordered words")
        reader = TemporalReader(8, {"reader_hidden_size": 16, "reader_layers": 2,
                                  "reader_attention_heads": 4, "reader_dropout": 0}).eval()
        hidden = torch.randn(1, 8, 8)
        mask = torch.tensor([[True, True, True, True, False, False, False, False]])
        baseline = reader(hidden, mask)[:, :4]
        hidden[:, 4:] = 10000
        assert torch.allclose(baseline, reader(hidden, mask)[:, :4], atol=1e-5), "padding must not change valid reader outputs"
        budget = root / "gpu-budget.jsonl"
        budget.write_text(json.dumps({"job_id": "earlier", "assignment_id": 1, "gpu_seconds": 3600}) + "\n")
        limited = Progress({"job_id": "limited", "assignment_id": 3, "output_root": str(root),
                            "training_config": {"gpu_ids": ["0"], "gpu_budget_path": str(budget), "gpu_budget_hours": 1}})
        assert limited.should_stop() and limited.stop_reason == "gpu_budget"
        limited.report("stopped")
        limited.report("stopped")
        assert len(budget.read_text().splitlines()) == 2, "repeated reports must not charge an attempt twice"
        atomic_json(root / "words.json", ["<unk>", "чай", "tea"])
        vocabulary = Vocabulary(root, "word_embeddings")
        assert vocabulary.decode([0, 2, 2, 0, 3, 0, 3]) == "чай tea tea"
        assert vocabulary.encode("чай неизвестно") == [2, 1]
        assert normalize("Tea, ЧАЙ!") == "tea чай"
        assert labelled_words("NASA, don't change 2026?") == [("nasa", 1, 2), ("don't", 0, 0), ("change", 0, 0), ("2026", 3, 0)]
        progress = Progress({"job_id": "control", "output_root": str(root), "assignment_id": 2})
        atomic_json(root / "control.json", {"action": "stop", "assignment_id": 1})
        assert not progress.should_stop()
        atomic_json(root / "control.json", {"action": "stop", "assignment_id": 2})
        assert progress.should_stop()
        progress.report("stopped", step=3)
        assert json.loads((root / "training-report.json").read_text())["assignment_id"] == 2
        (root / "bad.jsonl").write_text('{"audio_path":"../outside.wav","text":"test","language":"en"}\n')
        try:
            load_manifest(root / "bad.jsonl")
        except ValueError as error:
            assert "root" in str(error)
        else:
            raise AssertionError("audio files outside the dataset root must fail")
    print("ok: CTC gradients, masking, vocabulary, frozen encoder and attempt control")


if __name__ == "__main__":
    main()
