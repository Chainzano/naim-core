"""Whitespace limit for the JSON answers of Inkling 2 in vLLM."""

from __future__ import annotations

# This value keeps indentation with four spaces to depth 7 and with two spaces
# to depth 15.
MAX_WHITESPACE = 32


def install_inkling_json_whitespace_limit() -> bool:
    """Limit consecutive whitespace in the JSON part of Inkling 2 answers.

    The Inkling 2 parser of vLLM changes a JSON response format into a
    structural tag. The vLLM option ``disable_any_whitespace`` does not apply to
    this tag, and xgrammar has no limit by default. Thus the model can write
    whitespace between JSON tokens until the token limit. This hook changes only
    the function name that the Inkling parser uses, so other models do not
    change.

    Raise an exception if the vLLM or xgrammar build does not support the limit.
    """

    from vllm.parser import inkling
    from xgrammar.structural_tag import JSONSchemaFormat

    original = inkling.structured_outputs_to_format
    if getattr(original, "_naim_inkling_json_whitespace_limit", False):
        return False
    # Pydantic refuses an unknown field, and then each JSON request would fail.
    if "max_whitespace_cnt" not in JSONSchemaFormat.model_fields:
        raise RuntimeError("xgrammar JSONSchemaFormat has no max_whitespace_cnt")

    def limited(params):
        output_format = original(params)
        if (
            isinstance(output_format, JSONSchemaFormat)
            and output_format.max_whitespace_cnt is None
        ):
            output_format.max_whitespace_cnt = MAX_WHITESPACE
        return output_format

    setattr(limited, "_naim_inkling_json_whitespace_limit", True)
    inkling.structured_outputs_to_format = limited
    return True
