"""Shared transcript rules for dataset preparation, training and evaluation."""
import re
import unicodedata


def normalize(text):
    text = unicodedata.normalize("NFKC", str(text)).replace("’", "'").casefold()
    return " ".join(re.findall(r"\w+(?:'\w+)*", text, flags=re.UNICODE))
