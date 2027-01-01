"""Selection and single-read bounds for public site icons."""

import base64
import binascii
from pathlib import Path
import struct
import sys
import unittest
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "runtime/egress"))
from policy import Denied
from site_icons import SiteIcons, raster_icon
from transport import Document

ORIGIN = "https://publisher.example"
PAGE = ORIGIN + "/articles/report.html"


def png(width, height):
    def chunk(name, data):
        return struct.pack(">I", len(data)) + name + data + struct.pack(">I", binascii.crc32(name + data))

    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(bytes((1 + 3 * width) * height)))
            + chunk(b"IEND", b""))


def ico(frames):
    offset = 6 + 16 * len(frames)
    entries = []
    data = bytearray()
    for width, height, frame in frames:
        entries.append(struct.pack("<BBBBHHII", width % 256, height % 256, 0, 0,
                                   1, 32, len(frame), offset + len(data)))
        data.extend(frame)
    return struct.pack("<HHH", 0, 1, len(frames)) + b"".join(entries) + data


def dimensions(icon):
    return struct.unpack_from(">II", base64.b64decode(icon.split(",", 1)[1]), 16)


def document(content, url=PAGE, media_type="text/html"):
    return Document(url, media_type, content if isinstance(content, bytes) else content.encode())


class SiteIconTests(unittest.TestCase):
    def test_selects_small_relative_png_once(self):
        icons = SiteIcons()
        page = document("""
            <head>
              <link rel="apple-touch-icon" sizes="180x180" href="/touch.png">
              <link rel="icon" sizes="128x128" href="big.png">
              <link rel="icon" href="/assets/small.png">
              <link rel="icon" sizes="32x32" href="../assets/small.png">
              <link rel="icon" sizes="16x16 48x48" href="small.ico">
              <link rel="icon" sizes="32x32" href="//elsewhere.example/small.png">
              <link rel="icon" sizes="32x32" href="/tiny.svg">
            </head>
        """)
        calls = []

        def read(url):
            calls.append(url)
            return document(png(32, 32), url, "image/png")

        self.assertTrue(icons.from_document(page, "release-1")["iconLookupAvailable"])
        data = icons.read("release-1", PAGE, read)["iconDataUrl"]
        self.assertEqual(dimensions(data), (32, 32))
        self.assertEqual(icons.from_document(page, "release-2")["iconDataUrl"], data)
        self.assertEqual(calls, [ORIGIN + "/assets/small.png"])

    def test_falls_back_to_same_origin_favicon_before_any_read(self):
        icons = SiteIcons()
        page = document("""
            <head>
              <link rel="apple-touch-icon" href="/touch.png">
              <link rel="icon" sizes="180x180" href="huge.png">
              <link rel="icon" sizes="24x24" href="http://publisher.example/downgrade.png">
              <link rel="icon" sizes="24x24" href="/track.png?key=1">
              <link rel="icon" sizes="24x24" href="https://elsewhere.example/icon.png">
            </head>
        """)
        self.assertTrue(icons.from_document(page, "release")["iconLookupAvailable"])
        calls = []

        def read(url):
            calls.append(url)
            raise Denied("some_failure")

        self.assertEqual(icons.read("release", PAGE, read), {"siteName": "publisher.example"})
        self.assertEqual(calls, [ORIGIN + "/favicon.ico"])
        self.assertNotIn("iconLookupAvailable", icons.from_document(page, "future-release"))
        with self.assertRaises(Denied):
            icons.read("release", PAGE, read)
        self.assertEqual(len(calls), 1)

    def test_validates_embedded_png_and_prefers_32px(self):
        frames = ico([(128, 128, png(128, 128)), (32, 32, b"DIB" * 50),
                      (16, 16, png(16, 16)), (32, 32, png(32, 32))])
        self.assertEqual(dimensions(raster_icon(frames)), (32, 32))
        mismatch = ico([(16, 16, png(32, 32))])
        self.assertIsNone(raster_icon(mismatch))
        self.assertIsNone(raster_icon(frames[:30]))
        self.assertIsNone(raster_icon(ico([(32, 32, b"DIB" * 50)])))

    def test_no_retry_or_cross_origin_icon_on_failed_preferred_path(self):
        icons = SiteIcons()
        self.assertTrue(icons.from_document(document(
            '<link rel="icon" sizes="32x32" href="favicon.png">'), "release")["iconLookupAvailable"])
        calls = []

        def read(url):
            calls.append(url)
            return document(png(32, 32), "https://elsewhere.example/favicon.png", "image/png")

        self.assertEqual(icons.read("release", PAGE, read), {"siteName": "publisher.example"})
        self.assertEqual(calls, [ORIGIN + "/articles/favicon.png"])


if __name__ == "__main__":
    unittest.main()
