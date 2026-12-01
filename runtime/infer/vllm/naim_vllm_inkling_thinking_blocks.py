"""Limit of the thinking blocks before a JSON answer of Inkling 2 in vLLM."""

from __future__ import annotations

# vLLM applies thinking_token_budget to each block. Thus the reasoning before
# the answer can have four times the budget. In the tests, complete answers had
# a maximum of three blocks, and a limit of one block changed their decisions.
MAX_THINKING_BLOCKS = 4


def install_inkling_thinking_block_limit() -> bool:
    """Limit the thinking blocks before the JSON answer of Inkling 2.

    The Inkling 2 parser of vLLM changes a JSON response format into a
    structural tag that permits any number of thinking blocks before the
    answer. When the budget ends a block, the model can open a new block with a
    new budget. Thus the model can think until the token limit and give no
    answer. This hook changes only the name that the Inkling parser uses, so
    other models do not change.

    Raise an exception if the vLLM or xgrammar build does not support the limit.
    """

    from vllm.parser import inkling
    from xgrammar.structural_tag import RepeatFormat, StarFormat

    original = inkling.StarFormat
    if getattr(original, "_naim_inkling_thinking_block_limit", False):
        return False
    # A different class here means that the parser builds the blocks in a
    # different way.
    if original is not StarFormat:
        raise RuntimeError("the Inkling parser does not use the xgrammar StarFormat")

    def limited(*, content):
        return RepeatFormat(min=0, max=MAX_THINKING_BLOCKS, content=content)

    setattr(limited, "_naim_inkling_thinking_block_limit", True)
    inkling.StarFormat = limited
    return True
