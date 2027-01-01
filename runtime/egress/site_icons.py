"""Small raster site icons from pages already read by the public broker."""

import base64
import binascii
import re
import struct
import threading
import time
from html.parser import HTMLParser
from urllib.parse import urljoin, urlsplit

from policy import Denied, public_url

PNG_PREFIX = b"\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR"
MAX_ICON_BYTES = 12 * 1024
MAX_ICO_BYTES = MAX_ICON_BYTES * 4
ICON_TTL_SECONDS = 3600
PAGE_TTL_SECONDS = 900
IMAGE_TYPES = {"image/png", "image/x-icon", "image/vnd.microsoft.icon", "application/octet-stream"}
INLINE_PNG = "data:image/png;base64,"


def icon_data_url(data):
    if not data.startswith(PNG_PREFIX) or not 33 <= len(data) <= MAX_ICON_BYTES:
        return None
    width, height = struct.unpack_from(">II", data, 16)
    if not (1 <= width <= 64 and 1 <= height <= 64):
        return None
    # Keep only chunks needed for a static PNG. In particular do not pass
    # compressed text, profiles or animation frames to a native decoder.
    encoded = bytearray(data[:8])
    offset = 8
    has_pixels = False
    while offset + 12 <= len(data):
        size, chunk = struct.unpack_from(">I4s", data, offset)
        end = offset + size + 12
        if end > len(data):
            return None
        check, = struct.unpack_from(">I", data, end - 4)
        if binascii.crc32(data[offset + 4:end - 4]) != check:
            return None
        if chunk == b"IHDR" and offset != 8:
            return None
        if chunk == b"IDAT":
            has_pixels = True
        if chunk in {b"IHDR", b"PLTE", b"tRNS", b"IDAT", b"IEND"}:
            encoded += data[offset:end]
        elif not (chunk[0] & 32):
            return None
        if chunk == b"IEND":
            if size or end != len(data) or not has_pixels:
                return None
            return "data:image/png;base64," + base64.b64encode(encoded).decode("ascii")
        offset = end
    return None


def small_edge(width, height):
    return abs(max(width, height) - 32), abs(width - height)


def raster_icon(data):
    icon = icon_data_url(data)
    if icon or not 22 <= len(data) <= MAX_ICO_BYTES or data[:4] != b"\x00\x00\x01\x00":
        return icon
    count, = struct.unpack_from("<H", data, 4)
    if not 1 <= count <= 32 or 6 + 16 * count > len(data):
        return None
    # Some ICO files include a complete PNG. Check both the directory
    # bounds and the selected PNG. DIB entries need a different decoder.
    frames = []
    end_of_directory = 6 + 16 * count
    for index in range(count):
        entry = 6 + index * 16
        width, height, _, reserved, _, _, size, offset = struct.unpack_from("<BBBBHHII", data, entry)
        if (reserved or not (1 <= width <= 64 and 1 <= height <= 64) or
                offset < end_of_directory or not 33 <= size <= MAX_ICON_BYTES or offset + size > len(data)):
            continue
        png = data[offset:offset + size]
        if png.startswith(PNG_PREFIX) and struct.unpack_from(">II", png, 16) == (width, height):
            frames.append((small_edge(width, height), index, png))
    for _, _, png in sorted(frames):
        if icon := icon_data_url(png):
            return icon
    return None


class PageIdentity(HTMLParser):
    def __init__(self):
        super().__init__(convert_charrefs=True)
        self.name = ""
        self.links = []
        self.end_head = False

    def handle_endtag(self, tag):
        if tag == "head":
            self.end_head = True

    def handle_starttag(self, tag, attrs):
        if self.end_head:
            return
        attrs = {key: value or "" for key, value in attrs}
        if (tag == "meta" and not self.name and
                (attrs.get("property", "").lower() == "og:site_name" or
                 attrs.get("name", "").lower() == "application-name")):
            name = " ".join(attrs.get("content", "").split())
            if len(name) <= 64 and not re.search(r"[\x00-\x1f\x7f\u200e\u200f\u202a-\u202e\u2066-\u2069]", name):
                self.name = name
        if tag == "link" and len(self.links) < 32:
            rel = attrs.get("rel", "").lower().split()
            if "icon" in rel or "apple-touch-icon" in rel or "apple-touch-icon-precomposed" in rel:
                self.links.append((attrs.get("href", "").strip(), attrs.get("sizes", "").lower(),
                                   "icon" not in rel, attrs.get("type", "").split(";", 1)[0].strip().lower()))


def declared_size(sizes):
    dimensions = []
    for token in sizes.split():
        if match := re.fullmatch(r"([0-9]{1,5})x([0-9]{1,5})", token):
            dimensions.append(tuple(map(int, match.groups())))
    small = [small_edge(w, h) for w, h in dimensions if 1 <= w <= 64 and 1 <= h <= 64]
    if small:
        return min(small)
    return False if dimensions else None


def candidate_path(origin, page, links):
    candidates = {}
    for href, sizes, touch, media_type in links:
        if not 0 < len(href) <= 512 or href.lower().startswith("data:"):
            continue
        if media_type and media_type not in IMAGE_TYPES:
            continue
        size = declared_size(sizes)
        if size is False or (touch and size is None):
            continue
        try:
            candidate, _, _ = public_url(urljoin(page, href))
            parts = urlsplit(candidate)
        except (Denied, ValueError):
            continue
        extension = parts.path.lower()
        if (parts.scheme + "://" + parts.netloc != origin or parts.query or
                not extension.endswith((".png", ".ico"))):
            continue
        rank = (size is None, touch, size or (0, 0), extension.endswith(".ico"))
        if candidate not in candidates or rank < candidates[candidate]:
            candidates[candidate] = rank
    return min(candidates, key=candidates.get) if candidates else origin + "/favicon.ico"


class SiteIcons:
    def __init__(self):
        self.lock = threading.Lock()
        self.pages = {}
        self.cache = {}

    def from_document(self, document, research_token):
        if document.content_type.split(";", 1)[0].strip().lower() not in ("text/html", "application/xhtml+xml"):
            return {}
        page, host, _ = public_url(document.url)
        parts = urlsplit(page)
        origin = parts.scheme + "://" + parts.netloc
        parser = PageIdentity()
        parser.feed(document.body[:128 * 1024].decode("utf-8", errors="replace"))
        result = {"siteName": parser.name or host}
        seen_inline = set()
        for href, _, _, _ in parser.links:
            if href.startswith(INLINE_PNG) and len(href) <= len(INLINE_PNG) + 4 * (MAX_ICON_BYTES // 3):
                if href in seen_inline:
                    continue
                seen_inline.add(href)
                try:
                    icon = icon_data_url(base64.b64decode(href[len(INLINE_PNG):], validate=True))
                except binascii.Error:
                    continue
                if icon:
                    result["iconDataUrl"] = icon
                    return result

        candidate = candidate_path(origin, page, parser.links)
        with self.lock:
            now = time.monotonic()
            cached = self.cache.get(candidate)
            if cached and cached[0] > now and cached[1]:
                result["iconDataUrl"] = cached[1]
            elif research_token and (not cached or cached[0] <= now):
                self._put(self.pages, (research_token, page),
                          (now + PAGE_TTL_SECONDS, candidate, result["siteName"]), 512)
                result["iconLookupAvailable"] = True
        return result

    @staticmethod
    def _put(cache, key, value, limit):
        cache.pop(key, None)
        while len(cache) >= limit:
            cache.pop(next(iter(cache)))
        cache[key] = value

    def read(self, token, url, read):
        page, _, _ = public_url(url)
        with self.lock:
            now = time.monotonic()
            entry = self.pages.pop((token, page), None)
            if not entry or now >= entry[0]:
                raise Denied("invalid_site_icon_page")
            _, candidate, site_name = entry
            cached = self.cache.get(candidate)
            if cached and cached[0] > now:
                return self.result(site_name, cached[1])
            # Reserve this path before I/O, so a concurrent page cannot start
            # another lookup. Failure falls back to the site's label.
            self._put(self.cache, candidate, (now + 30, None), 256)
        icon = None
        try:
            document = read(candidate)
            actual_url, _, _ = public_url(document.url)
            if actual_url == candidate and document.content_type.split(";", 1)[0].strip().lower() in IMAGE_TYPES:
                icon = raster_icon(document.body)
        except (Denied, OSError):
            pass
        with self.lock:
            self._put(self.cache, candidate, (time.monotonic() + (ICON_TTL_SECONDS if icon else 300), icon), 256)
        return self.result(site_name, icon)

    @staticmethod
    def result(site_name, icon):
        result = {"siteName": site_name}
        if icon:
            result["iconDataUrl"] = icon
        return result
