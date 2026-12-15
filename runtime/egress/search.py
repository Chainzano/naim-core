"""Fixed public web search providers of the outbound broker.

The broker builds each provider request from the exact released query. The
query language selects only the provider market; the query bytes do not change.
A provider can return rows that do not match the query (Bing web RSS returns
popular pages for many queries), so each row must contain a query term.
"""

from __future__ import annotations

import json
import re
import xml.etree.ElementTree as ET
from html import unescape
from typing import Callable, NamedTuple
from urllib.parse import parse_qs, quote, urlencode, urlsplit

from policy import Denied

# Market, interface language and country of each supported query language.
MARKETS = {"en": ("en-US", "en", "US"), "ru": ("ru-RU", "ru", "RU")}

# Words that do not identify a topic. A row does not need to contain them.
STOP_WORDS = frozenset("""
a about after all an and any are as at be been before by can current did do does for from get had has have
how in info information into is it its latest me more most new news now of on or our out over recent show
tell that the their them then there these this to today top update updates was what when where which who
why will with you your
без в во где для до если есть же за и из или как какая какие какой когда кто ли на над не нет новости
новость о об обо от по под последние последний последняя последних почему при про с свежие сегодня сейчас
со так текущие то у что это
""".split())

# Bounds before the merge: items of one provider and characters of a field.
MAX_ITEMS = 30
TITLE_CHARS, SNIPPET_CHARS, PUBLISHED_CHARS = 300, 1200, 64

TAGS = re.compile(r"<[^>]*>")
WORDS = re.compile(r"\w+")


def query_language(query: str) -> str:
    # A Russian query often names a foreign subject in Latin letters, for
    # example "новости Artemis II". One Cyrillic letter selects Russian.
    return "ru" if any("Ѐ" <= c <= "ӿ" for c in query) else "en"


def query_terms(query: str) -> frozenset[str]:
    terms = set()
    for word in WORDS.findall(query.lower()):
        if len(word) < 3 or word in STOP_WORDS or word.isdigit():
            continue
        # A short stem also matches other word forms: "рубля" -> "руб",
        # "австралии" -> "австрал", "eggs" -> "egg".
        terms.add(word[:max(3, len(word) - 2)])
    return frozenset(terms)


def matches(row: dict, terms: frozenset[str]) -> bool:
    if not terms:
        return True
    text = " ".join((row["url"], row["title"], row["snippet"])).lower()
    return any(term in text for term in terms)


def plain(value, limit: int) -> str:
    return " ".join(unescape(TAGS.sub("", str(value or ""))).split())[:limit]


def parse_rss(body: bytes) -> list[dict]:
    # ElementTree does not fetch external entities. The transport limits the
    # input size before the parser receives bytes.
    try:
        root = ET.fromstring(body)
    except ET.ParseError as failure:
        raise Denied("invalid_search_response") from failure
    return [{"url": (item.findtext("link") or "").strip()[:8192],
             "title": plain(item.findtext("title"), TITLE_CHARS),
             "snippet": plain(item.findtext("description"), SNIPPET_CHARS),
             "published": plain(item.findtext("pubDate"), PUBLISHED_CHARS)}
            for item in root.findall("./channel/item")[:MAX_ITEMS]]


def parse_bing_news(body: bytes) -> list[dict]:
    rows = []
    for row in parse_rss(body):
        # Bing News links go through a click URL. The article URL is its
        # "url" parameter; a row without one is not used.
        link = urlsplit(row["url"])
        if link.hostname in {"www.bing.com", "bing.com"} and link.path.lower() == "/news/apiclick.aspx":
            row["url"] = parse_qs(link.query).get("url", [""])[0]
        rows.append(row)
    return rows


def parse_bing_web(body: bytes) -> list[dict]:
    return [{key: row[key] for key in ("url", "title", "snippet")} for row in parse_rss(body)]


def wikipedia_parser(language: str):
    def parse(body: bytes) -> list[dict]:
        try:
            found = json.loads(body)["query"]["search"]
        except (ValueError, KeyError, TypeError) as failure:
            raise Denied("invalid_search_response") from failure
        if not isinstance(found, list):
            raise Denied("invalid_search_response")
        rows = []
        for item in found[:MAX_ITEMS]:
            if not isinstance(item, dict) or not isinstance(item.get("title"), str):
                continue
            # Each title character that can change the path or query is encoded.
            url = f"https://{language}.wikipedia.org/wiki/" + quote(item["title"].replace(" ", "_"), safe="_()'")
            rows.append({"url": url, "title": plain(item["title"], TITLE_CHARS),
                         "snippet": plain(item.get("snippet"), SNIPPET_CHARS)})
        return rows
    return parse


class Provider(NamedTuple):
    url: str
    parse: Callable[[bytes], list[dict]]
    # Rows of this provider are used only when the query has a topic term.
    needs_terms: bool = False


def web_requests(query: str) -> list[Provider]:
    """Return the fixed provider requests, in result priority order."""
    language = query_language(query)
    market, interface, country = MARKETS[language]
    return [
        Provider("https://www.bing.com/news/search?" + urlencode(
            {"q": query, "format": "rss", "setmkt": market, "setlang": interface, "cc": country}), parse_bing_news),
        Provider(f"https://{language}.wikipedia.org/w/api.php?" + urlencode(
            {"action": "query", "list": "search", "srsearch": query, "srlimit": 10, "srprop": "snippet",
             "format": "json", "formatversion": 2, "utf8": 1}), wikipedia_parser(language)),
        # Bing web RSS ignores market parameters (it then returns no items), so
        # this request has none. It often returns unrelated popular pages, so
        # its rows are used only when the query term check can remove them.
        Provider("https://www.bing.com/search?" + urlencode({"format": "rss", "q": query}), parse_bing_web, True),
    ]


def merge(query: str, provider_rows: list[tuple[list[dict], bool]]) -> list[dict]:
    """Keep rows that contain a query term. Take one row of each provider in turn.

    `provider_rows` holds (rows, needs_terms) of each provider, in priority order.
    """
    terms = query_terms(query)
    queues = [[row for row in rows if matches(row, terms)] if terms or not needs_terms else []
              for rows, needs_terms in provider_rows]
    merged = []
    for index in range(max((len(rows) for rows in queues), default=0)):
        merged.extend(rows[index] for rows in queues if index < len(rows))
    return merged
