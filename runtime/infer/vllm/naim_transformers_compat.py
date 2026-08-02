"""Compatibility helpers for model metadata produced by newer Transformers releases."""

from __future__ import annotations

import importlib


def install_tokenizers_backend_compat() -> bool:
    """Expose the Transformers 5 tokenizer class name on Transformers 4.

    Some model repositories write ``TokenizersBackend`` to tokenizer_config.json.
    Transformers 4 can load the same tokenizer data through
    ``PreTrainedTokenizerFast``, but its AutoTokenizer registry cannot resolve the
    newer class name.  The compatibility class preserves that configured name and
    delegates all behavior to the supported fast tokenizer implementation.

    Return ``True`` when the compatibility class is installed.  Do not replace a
    native implementation supplied by the installed Transformers release.
    """

    import transformers

    if getattr(transformers, "TokenizersBackend", None) is not None:
        return False

    fast_tokenizer = getattr(transformers, "PreTrainedTokenizerFast", None)
    if fast_tokenizer is None:
        raise RuntimeError(
            "Transformers does not provide TokenizersBackend or "
            "PreTrainedTokenizerFast"
        )

    compatibility_class = type("TokenizersBackend", (fast_tokenizer,), {})
    compatibility_class.__module__ = transformers.__name__
    setattr(transformers, "TokenizersBackend", compatibility_class)

    tokenization_auto = importlib.import_module(
        "transformers.models.auto.tokenization_auto"
    )
    original_resolver = tokenization_auto.tokenizer_class_from_name
    if not getattr(original_resolver, "_naim_tokenizers_backend_compat", False):

        def compatible_resolver(class_name: str):
            if class_name == "TokenizersBackend":
                return compatibility_class
            return original_resolver(class_name)

        compatible_resolver._naim_tokenizers_backend_compat = True
        tokenization_auto.tokenizer_class_from_name = compatible_resolver
    return True
