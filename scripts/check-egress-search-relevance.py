#!/usr/bin/env python3
"""Manual live check of the outbound broker web search relevance.

Reads the fixed broker providers (runtime/egress/search.py) for a fixed query
set with the broker transport (same request headers, pinned public DNS) and
counts the results that contain an expected answer word. No grant, audit or
broker state is used. CI does not run this script: it needs the internet.

    python3 scripts/check-egress-search-relevance.py [--legacy] [--json]

The exit code is 1 when the share of relevant broker results is below --min-share.
"""

from __future__ import annotations

import argparse
import json
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from urllib.parse import urlencode, urlsplit

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "runtime/egress"))
from policy import public_url  # noqa: E402
from search import merge, parse_bing_web, web_requests  # noqa: E402
from transport import PinnedReader  # noqa: E402

# Query, kind and the words of a relevant result (lower case, any one).
QUERIES = [
    ("Artemis II mission latest news", "news", ["artemis"]),
    ("Artemis II news", "news", ["artemis"]),
    ("Bitcoin price news", "news", ["bitcoin"]),
    ("capital of Australia", "fact", ["canberra"]),
    ("Python 3.13 release date", "fact", ["3.13"]),
    ("новости Artemis II", "news", ["artemis", "артемид"]),
    ("курс рубля новости", "news", ["рубл"]),
    ("столица Австралии", "fact", ["канберр"]),
    ("высота Эвереста", "fact", ["эверест", "everest"]),
]


def read_rows(reader, url, parse):
    try:
        return parse(reader.get(url).body), ""
    except Exception as failure:  # one provider failure does not stop the check
        return [], type(failure).__name__ + ":" + str(failure)[:60]


def public_rows(rows, limit):
    results, seen = [], set()
    for row in rows:
        try:
            url = public_url(row["url"])[0]
        except Exception:
            continue
        if url not in seen:
            seen.add(url)
            results.append(dict(row, url=url))
        if len(results) == limit:
            break
    return results


def broker_search(reader, query, limit):
    requests = web_requests(query)
    with ThreadPoolExecutor(max_workers=len(requests)) as pool:
        outcomes = list(pool.map(lambda provider: read_rows(reader, provider.url, provider.parse), requests))
    errors = [error for _, error in outcomes if error]
    rows = merge(query, [(rows, provider.needs_terms) for (rows, _), provider in zip(outcomes, requests)])
    return public_rows(rows, limit), ";".join(errors)


def legacy_search(reader, query, limit):
    rows, error = read_rows(reader, "https://www.bing.com/search?" + urlencode({"format": "rss", "q": query}),
                            parse_bing_web)
    return public_rows(rows, limit), error


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--limit", type=int, default=5, help="results per query (default 5)")
    parser.add_argument("--min-share", type=float, default=0.6,
                        help="relevant share of all broker results needed (default 0.6)")
    parser.add_argument("--legacy", action="store_true",
                        help="also check the single Bing web RSS request (the adapter before 2026-12-15)")
    parser.add_argument("--json", action="store_true", help="print one JSON object per line")
    args = parser.parse_args()
    reader = PinnedReader()
    checks = [("broker", broker_search)] + ([("legacy", legacy_search)] if args.legacy else [])
    share = 0.0
    for name, search in checks:
        totals = [0, 0]
        for query, kind, words in QUERIES:
            results, error = search(reader, query, args.limit)
            relevant = sum(any(word in " ".join((row["url"], row["title"], row["snippet"])).lower() for word in words)
                           for row in results)
            totals[0] += relevant
            totals[1] += len(results)
            line = {"check": name, "query": query, "kind": kind, "relevant": relevant, "results": len(results),
                    "hosts": [urlsplit(row["url"]).hostname for row in results], "error": error}
            print(json.dumps(line, ensure_ascii=False) if args.json else
                  f"{name:7} {kind:5} {relevant}/{len(results)} {query:32} {' '.join(line['hosts'][:3])} {error}")
            time.sleep(0.5)
        if name == "broker":
            share = totals[0] / totals[1] if totals[1] else 0.0
        if not args.json:
            print(f"{name:7} total relevant {totals[0]}/{totals[1]}")
    return 0 if share >= args.min_share else 1


if __name__ == "__main__":
    raise SystemExit(main())
