"""Shared transcript rules for dataset preparation, training and evaluation."""
import re
import unicodedata


def normalize(text):
    text = unicodedata.normalize("NFKC", str(text)).replace("’", "'").casefold()
    return " ".join(re.findall(r"\w+(?:'\w+)*", text, flags=re.UNICODE))


def source_filter(recipe):
    """Exclude declared source rows; keep accepted human transcripts unchanged."""
    def folded(value):
        return unicodedata.normalize("NFKC", value).casefold().strip()
    filters = {}
    for key in ["exclude_text_values", "exclude_text_fragments"]:
        items = recipe.get(key, [])
        if not isinstance(items, list) or len(items) > 64 or any(
                not isinstance(item, str) or not item.strip() or len(item) > 512 for item in items):
            raise ValueError("source text filters require at most 64 nonempty strings, each at most 512 characters")
        filters[key] = [folded(item) for item in items]
    def excluded(text):
        value = folded(str(text))
        return value in filters["exclude_text_values"] or any(fragment in value for fragment in filters["exclude_text_fragments"])
    return excluded
