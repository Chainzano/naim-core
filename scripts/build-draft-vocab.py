#!/usr/bin/env python3
"""Build a draft vocabulary file for MTP speculative decoding.

The Vulkan llama.cpp build for Strix Halo (LLAMA_DRAFT_VOCAB) lets the MTP
draft head score only the most frequent tokens. The file holds one token id
per line, most frequent first. The control tokens of the model come first, so
that a draft can always end a turn. The target model still scores the full
vocabulary and checks each draft, so the file changes the draft acceptance
rate, not the output.

Usage:
  build-draft-vocab.py --model MODEL.gguf --tokenizer llama-tokenize \
      --gguf-py LLAMA_CPP/gguf-py --out FILE [--limit N] CORPUS_FILE_OR_FOLDER...
"""

import argparse
import ast
import collections
import subprocess
import sys
import tempfile
from pathlib import Path

CONTROL_TOKEN_TYPE = 3
CHUNK_CHARS = 8 * 1024 * 1024
CORPUS_SUFFIXES = {".md", ".txt", ".cpp", ".h", ".hpp", ".c", ".py", ".sh"}


def control_token_ids(model: Path, gguf_py: Path) -> list[int]:
    sys.path.insert(0, str(gguf_py))
    from gguf import GGUFReader  # pylint: disable=import-outside-toplevel

    types = GGUFReader(str(model)).fields["tokenizer.ggml.token_type"].contents()
    return [index for index, kind in enumerate(types) if kind == CONTROL_TOKEN_TYPE]


def corpus_files(paths: list[Path]) -> list[Path]:
    """Expand folders to their text files, in a stable order."""
    files: list[Path] = []
    for path in paths:
        if path.is_dir():
            files.extend(sorted(file for file in path.rglob("*")
                                if file.is_file() and file.suffix in CORPUS_SUFFIXES))
        else:
            files.append(path)
    return files


def corpus_chunks(files: list[Path]):
    """Yield the corpus text in chunks of about CHUNK_CHARS characters."""
    buffer: list[str] = []
    size = 0
    for file in files:
        text = file.read_text(encoding="utf-8", errors="ignore")
        buffer.append(text)
        size += len(text)
        if size >= CHUNK_CHARS:
            yield "\n".join(buffer)
            buffer, size = [], 0
    if buffer:
        yield "\n".join(buffer)


def token_ids(tokenizer: Path, model: Path, text: str) -> list[int]:
    with tempfile.NamedTemporaryFile("w", encoding="utf-8", suffix=".txt") as chunk:
        chunk.write(text)
        chunk.flush()
        result = subprocess.run(
            [str(tokenizer), "-m", str(model), "-f", chunk.name, "--ids",
             "--no-bos", "--no-parse-special", "--log-disable"],
            check=True, capture_output=True, text=True)
    return ast.literal_eval(result.stdout.strip().splitlines()[-1])


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--model", type=Path, required=True)
    parser.add_argument("--tokenizer", type=Path, required=True)
    parser.add_argument("--gguf-py", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--limit", type=int, default=65536,
                        help="number of ids to write (default: 65536)")
    parser.add_argument("corpus", type=Path, nargs="+",
                        help="text files or folders (folders: their text and source files)")
    args = parser.parse_args()

    counts: collections.Counter[int] = collections.Counter()
    for text in corpus_chunks(corpus_files(args.corpus)):
        counts.update(token_ids(args.tokenizer, args.model, text))

    control = control_token_ids(args.model, args.gguf_py)
    control_set = set(control)
    ordered = control + [token for token, _ in counts.most_common() if token not in control_set]
    kept = ordered[: args.limit]
    args.out.write_text("\n".join(str(token) for token in kept) + "\n", encoding="ascii")
    total = sum(counts.values())
    covered = sum(counts[token] for token in kept)
    print(f"tokens={total} distinct={len(counts)} written={len(kept)} "
          f"coverage={covered / total:.4f}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
