"""Install hash-checked public framework entrypoints when building an image."""
import argparse
import hashlib
from pathlib import Path
import urllib.request


DIFFUSERS_REVISION = "086bf9578c0f4acbc66e48cd1e7cc26befd9e10f"
DIFFUSERS_FILES = {
    "train_text_to_image.py": "24dfafb64965095dad2d777db2053e62e03cc965deec5cd4648545fb551d398f",
    "train_text_to_image_lora.py": "d9c42d59605d25dd8c71e671b0ce2f5c9c4f23676db97b8e2e2f47f99aa66a26",
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pack", required=True)
    pack = parser.parse_args().pack
    if pack != "diffusion": return
    target = Path("/opt/naim/frameworks/diffusers"); target.mkdir(parents=True)
    for name, expected in DIFFUSERS_FILES.items():
        url = f"https://raw.githubusercontent.com/huggingface/diffusers/{DIFFUSERS_REVISION}/examples/text_to_image/{name}"
        payload = urllib.request.urlopen(url, timeout=120).read()
        if hashlib.sha256(payload).hexdigest() != expected:
            raise ValueError("framework source checksum mismatch: " + name)
        (target / name).write_bytes(payload)


if __name__ == "__main__":
    main()
