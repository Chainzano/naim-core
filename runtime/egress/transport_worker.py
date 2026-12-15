"""Private subprocess entry point for the public reader. No listener or proxy."""

import json
import os
from pathlib import Path
import ssl
import sys

# Python -I excludes the script directory. Add only this fixed, installed path.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from policy import Denied
from transport import PinnedReader


def main():
    try:
        # Local work only before the gate: a warm worker waits there.
        tls = ssl.create_default_context()
        gate = int(os.environ.pop("NAIM_READER_GATE_FD"))
        try:
            if os.read(gate, 1) != b"1":
                raise Denied("release_cancelled")
        finally:
            os.close(gate)
        request = json.loads(sys.stdin.buffer.read(65536))
        document = PinnedReader(max_bytes=request["max_bytes"], timeout=request["timeout"],
                                redirects=request.get("redirects", True) is True,
                                tls=tls).get(request["url"])
        header = {"url": document.url, "content_type": document.content_type, "size": len(document.body)}
        sys.stdout.buffer.write(json.dumps(header).encode() + b"\n" + document.body)
    except Denied as failure:
        sys.stdout.buffer.write(json.dumps({"error": str(failure)}).encode() + b"\n")
    except Exception:
        sys.stdout.buffer.write(b'{"error":"upstream_unavailable"}\n')


if __name__ == "__main__":
    main()
