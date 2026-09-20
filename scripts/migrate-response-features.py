#!/usr/bin/env python3
"""Write an explicit v2 public-response configuration migration for review.

This does not access a running controller or change other planes. Apply the
output with the normal validated NAIM desired-state operation after review.
"""
import argparse
import json
import os
from pathlib import Path


def migrate(state):
    if state.get("version") != 2:
        raise ValueError("Expected one desired-state v2 document")
    interaction = state.get("interaction", {})
    if interaction.get("response_protocol") != "public-v1":
        raise ValueError("Only an explicitly selected public-v1 plane can be migrated")
    # setdefault makes repeated migrations safe and preserves operator choices.
    interaction.setdefault("response_streaming_enabled", True)
    interaction.setdefault("action_explanations_enabled",
                           interaction.get("intermediate_output_enabled", False))
    interaction.setdefault("reasoning_summaries_enabled", False)
    return state


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    result = migrate(json.loads(args.source.read_text()))
    # Never replace an existing configuration or backup.
    with os.fdopen(os.open(args.output, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), "w") as output:
        output.write(json.dumps(result, indent=2) + "\n")


if __name__ == "__main__":
    main()
