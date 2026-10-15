#!/usr/bin/env python3
"""List or upload persistent Voice Maker profiles through the plane API."""

from __future__ import annotations

import argparse
import json
import mimetypes
import pathlib
import secrets
import urllib.error
import urllib.parse
import urllib.request


def voices_url(api_base: str) -> str:
    base = api_base.strip().rstrip("/")
    if not base.startswith(("http://", "https://")):
        raise ValueError("--api-base must use HTTP or HTTPS")
    return base + "/audio/voices"


def authorization_headers(token: str) -> dict[str, str]:
    value = token.strip()
    return {"Authorization": "Bearer " + value} if value else {}


def multipart(fields: dict[str, str], audio_path: pathlib.Path) -> tuple[bytes, str]:
    boundary = "naim-voice-" + secrets.token_hex(12)
    chunks: list[bytes] = []
    for name, value in fields.items():
        chunks.extend([
            ("--" + boundary + "\r\n").encode(),
            (f'Content-Disposition: form-data; name="{name}"\r\n\r\n').encode(),
            value.encode("utf-8"),
            b"\r\n",
        ])
    mime = mimetypes.guess_type(audio_path.name)[0] or "application/octet-stream"
    chunks.extend([
        ("--" + boundary + "\r\n").encode(),
        (
            'Content-Disposition: form-data; name="audio_sample"; '
            f'filename="{audio_path.name}"\r\nContent-Type: {mime}\r\n\r\n'
        ).encode(),
        audio_path.read_bytes(),
        b"\r\n",
        ("--" + boundary + "--\r\n").encode(),
    ])
    return b"".join(chunks), "multipart/form-data; boundary=" + boundary


def send(request: urllib.request.Request) -> dict:
    try:
        with urllib.request.urlopen(request, timeout=300) as response:
            return json.loads(response.read().decode("utf-8") or "{}")
    except urllib.error.HTTPError as error:
        detail = error.read().decode("utf-8", errors="replace")
        raise RuntimeError(f"Voice Maker returned HTTP {error.code}: {detail}") from error


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--api-base", required=True, help="Voice Maker /v1 base or protected plane voice-maker base")
    parser.add_argument("--token", default="", help="NAIM bearer token for a protected plane route")
    subparsers = parser.add_subparsers(dest="command", required=True)
    subparsers.add_parser("list", help="List available voice profiles")
    upload = subparsers.add_parser("upload", help="Upload one consented reference recording")
    upload.add_argument("--name", required=True)
    upload.add_argument("--audio", required=True, type=pathlib.Path)
    upload.add_argument("--consent", required=True)
    upload.add_argument("--ref-text", default="")
    upload.add_argument("--description", default="")
    delete = subparsers.add_parser("delete", help="Delete one uploaded voice profile")
    delete.add_argument("--name", required=True)
    delete.add_argument("--confirm", action="store_true")
    args = parser.parse_args()

    url = voices_url(args.api_base)
    headers = authorization_headers(args.token)
    if args.command == "list":
        request = urllib.request.Request(url, headers=headers, method="GET")
    elif args.command == "delete":
        if not args.confirm:
            raise ValueError("delete requires --confirm")
        name = args.name.strip()
        if not name or "/" in name:
            raise ValueError("--name must identify one voice profile")
        request = urllib.request.Request(
            url + "/" + urllib.parse.quote(name), headers=headers, method="DELETE"
        )
    else:
        if not args.audio.is_file():
            raise ValueError("--audio must identify a readable audio file")
        body, content_type = multipart(
            {
                "name": args.name.strip(),
                "consent": args.consent.strip(),
                "ref_text": args.ref_text.strip(),
                "speaker_description": args.description.strip(),
            },
            args.audio,
        )
        request = urllib.request.Request(
            url,
            data=body,
            headers={**headers, "Content-Type": content_type},
            method="POST",
        )
    print(json.dumps(send(request), indent=2, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
