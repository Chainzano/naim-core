"""GPU qualification with generated UI content. No image file is written."""
import argparse
import hashlib
import importlib.metadata
import io
import json
from pathlib import Path
import time

from model import VisionModel
import model as model_module
from protocol import MODEL_ID, MODEL_REVISION


def available_memory():
    return next(int(line.split()[1]) * 1024 for line in
                Path("/proc/meminfo").read_text().splitlines() if line.startswith("MemAvailable:"))


def sample(russian, dark, scale=1):
    from PIL import Image, ImageDraw, ImageFont

    width, height = 1000 * scale, 640 * scale
    image = Image.new("RGB", (width, height), "#17212b" if dark else "#f2f4f7")
    draw = ImageDraw.Draw(image)
    font_path = Path("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf")
    if not font_path.is_file():
        raise RuntimeError("qualification_font_missing")
    font = ImageFont.truetype(str(font_path), 28 * scale)
    small = ImageFont.truetype(str(font_path), 22 * scale)
    foreground = "#ffffff" if dark else "#17212b"
    draw.text((30 * scale, 25 * scale), "Telegram - Synthetic test", font=font, fill=foreground)
    draw.rounded_rectangle((30 * scale, 130 * scale, 770 * scale, 260 * scale),
                           radius=12 * scale, fill="#263747" if dark else "#ffffff")
    incoming = "Привет! Когда ты приедешь?" if russian else "Hello! When will you arrive?"
    draw.text((55 * scale, 165 * scale), incoming, font=font, fill=foreground)
    draw.rectangle((30 * scale, 490 * scale, 770 * scale, 580 * scale),
                   fill="#263747" if dark else "#ffffff")
    draw.text((50 * scale, 515 * scale), "Сообщение" if russian else "Message", font=small,
              fill="#a8b5c2" if dark else "#5c6670")
    button = (800 * scale, 490 * scale, 975 * scale, 580 * scale)
    draw.rounded_rectangle(button, radius=10 * scale, fill="#2679c4")
    draw.text((810 * scale, 518 * scale), "Отправить" if russian else "Send", font=small, fill="white")
    memory = io.BytesIO()
    image.save(memory, format="PNG")
    image.close()
    return memory.getvalue(), incoming, [v / (width if i % 2 == 0 else height) for i, v in enumerate(button)]


def run(root):
    # This executable uses generated content only. Never enable this diagnostic
    # in the service, where model output can contain private window content.
    original_response = model_module.response
    def synthetic_response(text, **options):
        try:
            return original_response(text, **options)
        except ValueError:
            print(json.dumps({"syntheticResponsePrefix": text[:240]}), flush=True)
            raise
    model_module.response = synthetic_response
    before = available_memory()
    started = time.monotonic()
    model = VisionModel(root)
    loaded = time.monotonic() - started
    rows = []
    for index, (russian, dark, scale) in enumerate([(False, False, 1), (True, False, 1),
                                                  (False, True, 2), (True, True, 2)]):
        if available_memory() < 4 * 1024**3:
            raise RuntimeError("host_memory_reserve_reached")
        png, incoming, button = sample(russian, dark, scale)
        for operation in ["read", "locate"]:
            metadata = {"operation": operation, "query": (
                "Transcribe the complete visible incoming message verbatim, in its original language."
                if operation == "read" else "Locate the Send button used to submit the message.")}
            tick = time.monotonic()
            result = model.predict(metadata, png)
            elapsed = time.monotonic() - tick
            if operation == "read":
                passed = incoming.casefold() in result["result"]["text"].casefold()
            else:
                passed = any(button[0] <= (target["box"][0] + target["box"][2]) / 2 <= button[2]
                             and button[1] <= (target["box"][1] + target["box"][3]) / 2 <= button[3]
                             for target in result["result"]["targets"])
            row = {"case": index, "russian": russian, "dark": dark, "scale": scale,
                   "operation": operation, "seconds": round(elapsed, 3), "passed": passed,
                   **result}
            rows.append(row)
            print(json.dumps({"case": index, "operation": operation, "passed": passed,
                              "seconds": row["seconds"], "syntheticResult": result["result"]}), flush=True)
    code = hashlib.sha256()
    for name in ["model.py", "protocol.py", "qualify.py", "model.lock.json"]:
        code.update((Path(__file__).parent / name).read_bytes())
    return {"model": MODEL_ID, "revision": MODEL_REVISION, "runtimeSha256": code.hexdigest(),
            "loadSeconds": round(loaded, 3), "hostAvailableBefore": before,
            "hostAvailableAfter": available_memory(), "gpu": model.torch.cuda.get_device_name(0),
            "versions": {name: importlib.metadata.version(name)
                         for name in ["torch", "transformers", "Pillow", "huggingface-hub"]},
            "imageSource": "generated in memory", "imageFilesWritten": False,
            "passed": all(row["passed"] for row in rows), "checks": rows}


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--model-root", required=True)
    args = parser.parse_args()
    try:
        result = run(args.model_root)
        print("QUALIFICATION_JSON=" + json.dumps(result, ensure_ascii=True), flush=True)
        raise SystemExit(0 if result["passed"] else 2)
    except Exception as error:
        # Inputs are synthetic, but keep the same no-body logging discipline.
        print(json.dumps({"status": "qualification_failed", "errorType": type(error).__name__,
                          "error": str(error)[:512]}), flush=True)
        raise SystemExit(1)
