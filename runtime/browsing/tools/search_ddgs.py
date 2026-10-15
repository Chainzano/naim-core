#!/usr/bin/env python3
"""Return bounded DDGS search results to the NAIM WebGateway."""

import json
import sys
from urllib.parse import urlsplit

from ddgs import DDGS


def main() -> int:
    if len(sys.argv) != 5:
        return 2
    query = sys.argv[1]
    domain = sys.argv[3].lower()
    fallback_query = sys.argv[4]
    try:
        limit = max(1, min(int(sys.argv[2]), 20))
    except ValueError:
        return 2

    def on_domain(rows: list[dict]) -> list[dict]:
        if not domain:
            return rows
        selected = []
        for row in rows:
            if not isinstance(row, dict):
                continue
            try:
                host = (urlsplit(str(row.get("href") or row.get("url") or "")).hostname or "").lower()
            except ValueError:
                continue
            if host == domain or host.endswith("." + domain):
                selected.append(row)
        return selected

    error = None
    try:
        rows = on_domain(DDGS(timeout=4).text(query, max_results=limit, backend="yahoo"))
    except Exception as failure:
        rows = []
        error = str(failure)
    if not rows or (domain and fallback_query and fallback_query != query):
        try:
            fallback_rows = on_domain(DDGS(timeout=4).text(
                fallback_query or query, max_results=limit, backend="auto"))
            seen = {str(row.get("href") or row.get("url") or "") for row in rows if isinstance(row, dict)}
            for row in fallback_rows:
                if not isinstance(row, dict):
                    continue
                url = str(row.get("href") or row.get("url") or "")
                if url not in seen:
                    rows.append(row)
                    seen.add(url)
                if len(rows) >= limit:
                    break
        except Exception as failure:
            error = str(failure)
    if not rows:
        print(json.dumps({"error": error or "No results found", "results": []}))
        return 1
    results = []
    for row in rows:
        if not isinstance(row, dict):
            continue
        results.append(
            {
                "url": str(row.get("href") or row.get("url") or ""),
                "title": str(row.get("title") or ""),
                "snippet": str(row.get("body") or row.get("description") or ""),
            }
        )
    print(json.dumps({"results": results}, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
