"""Train-only KenLM artifacts and compact-token Flashlight integration."""
from functools import lru_cache
import json
import math
from pathlib import Path
import subprocess


FORMAT = "kenlm-word-v1"


@lru_cache(maxsize=4)
def load_model(path, manifest_sha256):
    import kenlm
    return kenlm.Model(path)


def checked_model(root, config):
    from artifact_transfer import safe_relative
    from executor_sdk import checksum
    root = Path(root).resolve()
    path = root / safe_relative(config["ctc_lm_path"])
    if not path.resolve().is_relative_to(root) or not path.is_file() or checksum(path) != config["ctc_lm_sha256"]:
        raise ValueError("the saved language model differs from its checked package")
    metadata = json.loads((path.parent / "language-model.json").read_text())
    if metadata["vocabulary_sha256"] != checksum(root / "words.json") or metadata["language"] != config["ctc_lm_language"]:
        raise ValueError("language model vocabulary or language differs from the checked package")
    return load_model(str(path.resolve()), config["ctc_lm_sha256"])


def flashlight_model(model, words):
    """Map compact acoustic IDs to words, retaining Flashlight's state trie."""
    import kenlm
    from flashlight.lib.text.decoder import LM, LMState

    class WordLM(LM):
        def __init__(self):
            super().__init__()
            self.states, self.scores = {}, {}

        def start(self, start_with_nothing):
            state, native = LMState(), kenlm.State()
            if start_with_nothing:
                model.NullContextWrite(native)
            else:
                model.BeginSentenceWrite(native)
            self.states[state] = native
            return state

        def transition(self, state, token, word):
            child = state.child(token)
            if child not in self.states:
                native = kenlm.State()
                score = model.BaseScore(self.states[state], word, native) * math.log(10)
                self.states[child], self.scores[child] = native, score
            return child, self.scores[child]

        def score(self, state, token):
            if not 0 < token < len(words):
                raise ValueError("language model received a blank or unmapped acoustic token")
            return self.transition(state, token, words[token])

        def finish(self, state):
            return self.transition(state, -1, "</s>")

    return WordLM()


def main():
    from executor_sdk import artifact, checksum, emit, request, result, stopped
    from executors.framework_support import checked_input
    from executors.speech_inputs import read_rows
    from progress import atomic_json
    from speech_text import normalize
    value = request()
    source, vocabulary = [checked_input(value, key) for key in ["dataset", "model"]]
    config = value["parameters"]
    root = Path(value["output_root"]) / "language-model"
    root.mkdir()
    words = Path(vocabulary["path"]) / "words.json"
    if not words.is_file():
        raise ValueError("word language models need a saved word-reader dictionary")
    count = 0
    with (root / "training.txt").open("w", encoding="utf-8") as writer:
        for row in read_rows(source, "train"):
            if stopped():
                raise InterruptedError("language model preparation stopped")
            if row["language"] == config["language"]:
                text = normalize(row["text"])
                if text:
                    writer.write(text + "\n")
                    count += 1
    if not count:
        raise ValueError("the selected language has no training text")
    emit("events", phase="building-language-model", training_rows=count, order=config["order"])
    with (root / "training.txt").open("rb") as source_text, (root / "model.arpa").open("wb") as output:
        subprocess.run(["lmplz", "-o", str(config["order"]), "--discount_fallback", "--memory", "512M",
                        "--temp_prefix", str(root / "temporary")], stdin=source_text, stdout=output, check=True)
    (root / "training.txt").unlink()
    atomic_json(root / "language-model.json", {"format": FORMAT, "language": config["language"],
        "order": config["order"], "split": "train", "training_rows": count, "dataset_id": source["sha256"],
        "vocabulary_sha256": checksum(words), "model_sha256": checksum(root / "model.arpa")})
    result({"model": artifact("model", root, format=FORMAT, complete=True)})


if __name__ == "__main__":
    main()
