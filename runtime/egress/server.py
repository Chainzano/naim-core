#!/usr/bin/env python3
"""NAIM outbound broker. No generic proxy, CONNECT, uploads or ambient cookies."""

from __future__ import annotations

import argparse
import base64
import hashlib
import hmac
import json
import os
import secrets
import sqlite3
import socket
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from html import unescape
from html.parser import HTMLParser
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlencode

from policy import Denied, ReleasePolicy, canonical, digest, load_issuers, parse_document, public_url
from search import merge, web_requests
from site_icons import MAX_ICO_BYTES, SiteIcons
from transport import PublicReader


class ImageResults(HTMLParser):
    def __init__(self):
        super().__init__(convert_charrefs=True)
        self.rows = []

    def handle_starttag(self, tag, attrs):
        if tag != "a":
            return
        attrs = dict(attrs)
        if "m" not in attrs:
            return
        try:
            row = json.loads(attrs["m"])
        except (ValueError, TypeError):
            return
        if not isinstance(row, dict):
            return
        self.rows.append({"url": row.get("murl", ""), "source_url": row.get("purl", ""),
                          "title": row.get("t", ""), "snippet": row.get("desc", "")})


class Broker:
    def __init__(self, policy, state_root, reader=None):
        self.policy = policy
        self.reader = reader or PublicReader()
        self.icon_reader = PublicReader(max_bytes=MAX_ICO_BYTES, timeout=0.8)
        self.site_icons = SiteIcons()
        self.state_root = Path(state_root)
        self.state_root.mkdir(mode=0o700, parents=True, exist_ok=True)
        self.audit_key_path = self.state_root / "audit.key"
        if not self.audit_key_path.exists():
            fd = os.open(self.audit_key_path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
            with os.fdopen(fd, "wb") as handle:
                handle.write(os.urandom(32))
        self.audit_key = self.audit_key_path.read_bytes()
        self.db = sqlite3.connect(self.state_root / "releases.sqlite", check_same_thread=False)
        os.chmod(self.state_root / "releases.sqlite", 0o600)
        self.db.execute("CREATE TABLE IF NOT EXISTS used (issuer TEXT, nonce TEXT, expires REAL, PRIMARY KEY(issuer,nonce))")
        self.db.execute("CREATE TABLE IF NOT EXISTS refs (token TEXT PRIMARY KEY, authority TEXT, url TEXT, expires REAL)")
        self.db.execute("CREATE TABLE IF NOT EXISTS research (token TEXT PRIMARY KEY, authority TEXT, expires REAL, request_key TEXT UNIQUE NOT NULL)")
        if {row[1] for row in self.db.execute("PRAGMA table_info(research)")} != {"token", "authority", "expires", "request_key"}:
            self.db.close()
            raise ValueError("unsupported_public_research_state_schema")
        self.db.execute("CREATE TABLE IF NOT EXISTS revoked (release TEXT PRIMARY KEY, expires REAL)")
        # Reads of each skill egress grant in the last hour, for its rate limit.
        self.db.execute("CREATE TABLE IF NOT EXISTS grant_calls (release TEXT NOT NULL, at REAL NOT NULL)")
        self.db.execute("CREATE INDEX IF NOT EXISTS grant_calls_release ON grant_calls (release, at)")
        self.db.commit()
        self.lock = threading.Lock()
        self.active_readers = {}

    def close(self):
        self.icon_reader.close()
        self.db.close()

    def audit(self, release, kind, outcome):
        # No query, URL path, body, source bytes, raw principal/task or token.
        authority = {key: release.get(key, "") for key in ("issuer", "principal", "plane", "task")}
        record = {"at": int(time.time()), "authority": hmac.new(self.audit_key, canonical(authority), hashlib.sha256).hexdigest(),
                  "kind": kind if kind in {"public.fetch", "public.search", "public.research", "public.site_icon", "skill.fetch"} else "unknown",
                  "outcome": outcome}
        if kind == "skill.fetch":
            # A keyed hash of the skill and package: a grant read can be told
            # apart without the raw ids in the file.
            binding = [release.get("skillId", ""), release.get("packageSha256", "")]
            record["skill"] = hmac.new(self.audit_key, canonical(binding), hashlib.sha256).hexdigest()
        data = canonical(record) + b"\n"
        with self.lock:
            path = self.state_root / "audit.jsonl"
            # Bound the active audit file; keep one previous file. Operational
            # aggregation must retain the same metadata-only schema.
            if path.exists() and path.stat().st_size + len(data) > 8 * 1024 * 1024:
                path.replace(self.state_root / "audit.previous.jsonl")
            fd = os.open(path, os.O_WRONLY | os.O_APPEND | os.O_CREAT, 0o600)
            with os.fdopen(fd, "ab") as handle:
                handle.write(data)

    def execute(self, payload):
        release = {}
        kind = "unknown"
        skill_grant = False
        research_token = None
        try:
            if not isinstance(payload, dict) or set(payload) != {"authorization", "operation"}:
                raise Denied("invalid_request")
            operation = payload["operation"]
            authorization = payload["authorization"]
            if operation == {"kind": "public.revoke"}:
                return self.revoke(authorization)
            if isinstance(authorization, dict) and set(authorization) == {"research"}:
                research_token = authorization["research"]
                with self.lock:
                    row = self.db.execute("SELECT authority,expires FROM research WHERE token=?",
                                          (research_token,)).fetchone()
                if not row or row[1] <= time.time():
                    raise Denied("invalid_public_research")
                release = json.loads(row[0])
                if not isinstance(operation, dict):
                    raise Denied("invalid_public_research_operation")
                issuer = self.policy.active_issuer(release["issuer"])
                if operation.get("kind") == "public.site_icon":
                    if (set(operation) != {"kind", "url"} or
                            release["operation"].get("searchKind") != "web"):
                        raise Denied("invalid_public_research_operation")
                    self.policy.validate_operation({"kind": "public.fetch", "url": operation["url"]},
                                                   issuer.operations)
                    self.policy.validate_authority(release, "public.fetch")
                else:
                    if operation.get("kind") not in {"public.search", "public.fetch"}:
                        raise Denied("invalid_public_research_operation")
                    self.policy.validate_operation(operation, issuer.operations)
                    self.policy.validate_authority(release, operation["kind"])
            elif isinstance(authorization, dict) and set(authorization) == {"reference"}:
                with self.lock:
                    row = self.db.execute("SELECT authority,url,expires FROM refs WHERE token=?", (authorization["reference"],)).fetchone()
                if not row or row[2] <= time.time() or operation != {"kind": "public.fetch", "url": row[1]}:
                    raise Denied("invalid_public_reference")
                release = json.loads(row[0])
                self.policy.validate_authority(release)
            elif isinstance(authorization, dict) and set(authorization) == {"skillGrant", "skillId", "packageSha256"}:
                # A long-lived grant of one skill package. It authorizes only a
                # GET whose URL matches a declared template, with no redirect.
                if (not isinstance(operation, dict) or set(operation) != {"kind", "url"} or
                        operation.get("kind") != "public.fetch"):
                    raise Denied("invalid_skill_grant_operation")
                release, templates = self.policy.verify_skill_grant(
                    authorization["skillGrant"], authorization["skillId"], authorization["packageSha256"])
                public_url(operation["url"])
                if not any(template.matches(operation["url"]) for template in templates):
                    raise Denied("egress_not_declared")
                skill_grant = True
            else:
                research = isinstance(operation, dict) and operation.get("kind") == "public.research"
                # Existing public contexts can be reopened for their original
                # lifetime. This longer window cannot create a new context.
                release = self.policy.verify(authorization, operation, max_age=900 if research else 120)
                with self.lock, self.db:
                    self.db.execute("DELETE FROM used WHERE expires < ?", (time.time(),))
                    if operation["kind"] != "public.research":
                        try:
                            self.db.execute("INSERT INTO used VALUES (?,?,?)", (release["issuer"], release["nonce"], release["expiresAt"]))
                        except sqlite3.IntegrityError as failure:
                            raise Denied("release_replayed") from failure
            with self.lock:
                cancelled = self.db.execute("SELECT 1 FROM revoked WHERE release=? AND expires>?",
                                            (release["releaseId"], time.time())).fetchone()
            if cancelled:
                raise Denied("release_cancelled")
            if skill_grant:
                self.count_grant_call(release)
            kind = "skill.fetch" if skill_grant else operation["kind"]
            if kind == "public.research":
                result = self.begin_research(release)
            elif kind == "public.site_icon":
                result = self.site_icons.read(
                    research_token, operation["url"],
                    lambda url: self.read(url, release, redirects=False, reader=self.icon_reader))
            elif kind in {"public.fetch", "skill.fetch"}:
                document = self.read(operation["url"], release, redirects=not skill_grant)
                result = {"url": document.url, "contentType": document.content_type,
                          "bodyBase64": base64.b64encode(document.body).decode("ascii"),
                          "sha256": digest(document.body)}
                if not skill_grant:
                    token = (research_token if release.get("operation", {}).get("searchKind") == "web"
                             else None)
                    try:
                        site = self.site_icons.from_document(document, token)
                    except (AssertionError, Denied, UnicodeError, ValueError):
                        site = {}
                    if site:
                        result["site"] = site
            else:
                result = self.search(operation, release)
                # These opaque capabilities authorize only URLs already read
                # from this public provider response. They cannot authorize a
                # new query, append private data or change a request method.
                try:
                    self.policy.validate_authority(release)
                    may_follow = True
                except Denied:
                    may_follow = False
                if may_follow:
                    for row in result["results"]:
                        row["readAuthorization"] = self.reference(release, row["url"])
                        if row.get("source_url"):
                            row["sourceReadAuthorization"] = self.reference(release, row["source_url"])
            self.assert_active(release)
            self.audit(release, kind, "allowed")
            return result
        except Denied as failure:
            self.audit(release, kind, str(failure))
            raise

    def count_grant_call(self, release):
        now = time.time()
        with self.lock, self.db:
            self.db.execute("DELETE FROM grant_calls WHERE at < ?", (now - 3600,))
            used = self.db.execute("SELECT count(*) FROM grant_calls WHERE release=?",
                                   (release["releaseId"],)).fetchone()[0]
            if used >= release["ratePerHour"]:
                raise Denied("skill_grant_rate_limited")
            self.db.execute("INSERT INTO grant_calls VALUES (?,?)", (release["releaseId"], now))

    def begin_research(self, release):
        # This bearer stays only in the trusted public executor. It must never
        # enter the private model, a tool result, a file or model messages.
        # The signed seed is immutable; there is no append/update endpoint.
        request_key = digest(canonical([release["issuer"], release["nonce"]]))
        with self.lock, self.db:
            if self.db.execute("SELECT 1 FROM revoked WHERE release=? AND expires>?",
                               (release["releaseId"], time.time())).fetchone():
                raise Denied("release_cancelled")
            existing = self.db.execute(
                "SELECT token,authority,expires FROM research WHERE request_key=?",
                (request_key,)).fetchone()
            if existing:
                if canonical(json.loads(existing[1])) != canonical(release):
                    raise Denied("release_identity_changed")
                if existing[2] <= time.time():
                    raise Denied("public_research_expired")
                token = existing[0]
            else:
                if self.policy.clock() >= release["issuedAt"] + 120:
                    raise Denied("expired_release")
                token = secrets.token_hex(32)
                self.db.execute("DELETE FROM research WHERE expires < ?", (time.time(),))
                if self.db.execute("SELECT count(*) FROM research").fetchone()[0] >= 4096:
                    raise Denied("public_research_limit")
                try:
                    self.db.execute("INSERT INTO used VALUES (?,?,?)",
                                    (release["issuer"], release["nonce"], release["expiresAt"]))
                except sqlite3.IntegrityError as failure:
                    raise Denied("research_state_unavailable") from failure
                self.db.execute("INSERT INTO research VALUES (?,?,?,?)",
                                (token, json.dumps(release), release["issuedAt"] + 900, request_key))
        return {"researchAuthorization": {"research": token}, "seed": release["operation"]["seed"],
                "searchKind": release["operation"]["searchKind"]}

    def revoke(self, authorization):
        if isinstance(authorization, dict) and set(authorization) == {"releases"}:
            releases = authorization["releases"]
            if not isinstance(releases, list) or not 1 <= len(releases) <= 512:
                raise Denied("invalid_revocation_batch")
            for release in releases:
                # Nested batches are not a transport or authority escape.
                if not isinstance(release, dict) or set(release) not in ({"meshApproval"}, {"reference"}):
                    raise Denied("invalid_revocation_batch")
            for release in releases:
                self.revoke(release)
            return {"revoked": True, "count": len(releases)}
        # A bearer can destroy its own release, never grant another one. The
        # original signed proof can also cancel unused sibling operations.
        if isinstance(authorization, dict) and set(authorization) == {"reference"}:
            with self.lock:
                row = self.db.execute("SELECT authority FROM refs WHERE token=?", (authorization["reference"],)).fetchone()
            if not row:
                return {"revoked": True}
            release = json.loads(row[0])
        else:
            try:
                operations = authorization["meshApproval"]["payload"]["approval"]["egressRelease"]["operations"]
                operation = operations[0]
            except (KeyError, IndexError, TypeError) as failure:
                raise Denied("invalid_release") from failure
            if isinstance(operation, dict) and operation.get("kind") == "skill.egress_grant":
                try:
                    release, _ = self.policy.verify_skill_grant(authorization, None, None, any_binding=True)
                except Denied as failure:
                    if str(failure) == "skill_grant_expired":
                        return {"revoked": True}
                    raise
            else:
                release = self.policy.verify(authorization, operation, max_age=900)
        # A grant stays revoked until its own expiry; a call release for 900 s.
        until = release["expiresAt"] if "skillId" in release else release["issuedAt"] + 900
        with self.lock:
            self.db.execute("DELETE FROM revoked WHERE expires < ?", (time.time(),))
            self.db.execute("INSERT OR REPLACE INTO revoked VALUES (?,?)", (release["releaseId"], until))
            self.db.commit()
            readers = tuple(self.active_readers.get(release["releaseId"], ()))
        # The fixed reader does not execute model code or spawn descendants.
        # Reap it before returning the revoke acknowledgement, including DNS
        # and redirect work. The reader's own finally block is idempotent.
        for process in readers:
            if process.poll() is None:
                process.kill()
            process.wait()
        self.audit(release, "unknown", "release_cancelled")
        return {"revoked": True}

    def assert_active(self, release):
        self.policy.validate_authority(release, release.get("operation", {}).get("kind", "public.fetch"))
        with self.lock:
            if self.db.execute("SELECT 1 FROM revoked WHERE release=? AND expires>?",
                               (release["releaseId"], time.time())).fetchone():
                raise Denied("release_cancelled")

    def read(self, url, release, redirects=True, reader=None):
        def register(process):
            with self.lock:
                if self.db.execute("SELECT 1 FROM revoked WHERE release=? AND expires>?",
                                   (release["releaseId"], time.time())).fetchone():
                    raise Denied("release_cancelled")
                self.active_readers.setdefault(release["releaseId"], set()).add(process)
            def unregister():
                with self.lock:
                    readers = self.active_readers.get(release["releaseId"], set())
                    readers.discard(process)
                    if not readers:
                        self.active_readers.pop(release["releaseId"], None)
            return unregister
        self.assert_active(release)
        reader = reader or self.reader
        try:
            document = (reader.get(url, control=register) if redirects else
                        reader.get(url, control=register, redirects=False))
        except Exception:
            self.assert_active(release)
            raise
        self.assert_active(release)
        return document

    def reference(self, release, url):
        public_url(url)
        token = secrets.token_hex(32)
        authority = {key: release[key] for key in ("issuer", "principal", "plane", "task", "target", "enrollment", "releaseId", "issuedAt")}
        with self.lock:
            self.db.execute("DELETE FROM refs WHERE expires < ?", (time.time(),))
            count = self.db.execute("SELECT count(*) FROM refs").fetchone()[0]
            if count >= 4096:
                raise Denied("public_reference_limit")
            self.db.execute("INSERT INTO refs VALUES (?,?,?,?)", (token, json.dumps(authority), url, release["issuedAt"] + 900))
            self.db.commit()
        return {"reference": token}

    def search(self, operation, release):
        # A fixed provider adapter constructs the whole external request.
        # Neither model nor caller can supply a provider URL, headers or body.
        query = operation["query"]
        if operation["searchKind"] == "images":
            document = self.read("https://www.bing.com/images/search?" + urlencode({"q": query, "adlt": "moderate"}), release)
            parser = ImageResults()
            parser.feed(document.body.decode("utf-8", errors="replace"))
            rows = [dict(row, title=unescape(str(row["title"])), snippet=unescape(str(row["snippet"])))
                    for row in parser.rows]
            failed = 0
        else:
            rows, failed = self.search_web(query, release)
        results, seen = [], set()
        for row in rows:
            try:
                url, _, _ = public_url(row["url"])
                if operation["searchKind"] == "images":
                    public_url(row["source_url"])
            except (Denied, TypeError):
                continue
            if url in seen:
                continue
            seen.add(url)
            row["url"] = url
            row["title"] = str(row["title"])[:300]
            row["snippet"] = str(row["snippet"])[:1200]
            if row.get("published"):
                row["published"] = str(row["published"])[:64]
            else:
                row.pop("published", None)
            results.append(row)
            if len(results) == operation["limit"]:
                break
        # failedProviders: the count of providers that gave no rows because
        # of an error. No provider name or error text is returned.
        return {"results": results, "backend": "naim-egress-search", "searchKind": operation["searchKind"],
                "failedProviders": failed}

    def search_web(self, query, release):
        # The fixed providers are read in parallel: the request deadline of the
        # server is 25 s and each read can use 20 s. A provider that fails or
        # returns an invalid body is skipped; all must fail to fail the search.
        # Other exceptions are defects and stop the search.
        providers = web_requests(query)
        with ThreadPoolExecutor(max_workers=len(providers)) as pool:
            futures = [pool.submit(self.read, provider.url, release) for provider in providers]
            provider_rows, failures = [], []
            for future, provider in zip(futures, providers):
                try:
                    provider_rows.append((provider.parse(future.result().body), provider.needs_terms))
                except (Denied, OSError) as failure:
                    failures.append(failure)
                    provider_rows.append(([], provider.needs_terms))
        # A cancelled or changed release stops the search, whatever the
        # providers returned.
        self.assert_active(release)
        if len(failures) == len(providers):
            raise failures[0]
        return merge(query, provider_rows), len(failures)


class Server(ThreadingHTTPServer):
    daemon_threads = True
    request_queue_size = 16
    request_timeout = 25

    def __init__(self, address, broker):
        self.broker = broker
        self.slots = threading.BoundedSemaphore(16)
        super().__init__(address, Handler)

    def get_request(self):
        request, address = super().get_request()
        request.settimeout(self.request_timeout)
        return request, address

    def process_request(self, request, client_address):
        if not self.slots.acquire(blocking=False):
            request.close()
            return
        try:
            super().process_request(request, client_address)
        except BaseException:
            self.slots.release()
            raise

    def process_request_thread(self, request, client_address):
        # Created only after admission: at most 16 watchdogs. An idle socket
        # timeout alone does not stop a slowly streamed request header/body.
        def expire():
            try:
                request.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            request.close()
        watchdog = threading.Timer(self.request_timeout, expire)
        watchdog.daemon = True
        watchdog.start()
        try:
            super().process_request_thread(request, client_address)
        finally:
            watchdog.cancel()
            self.slots.release()

    def handle_error(self, request, client_address):
        # Socket errors must not print paths, query strings or request data.
        pass


class Handler(BaseHTTPRequestHandler):
    server_version = "NAIM-Outbound/1"

    def log_message(self, *_):
        # Default handler logs untrusted paths and may expose data in a query.
        pass

    def respond(self, status, value):
        body = canonical(value)
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)
        self.close_connection = True

    def do_GET(self):
        if self.path == "/health":
            self.respond(200, {"status": "ok"})
        else:
            self.respond(405, {"error": "proxy_not_supported"})

    def do_CONNECT(self):
        self.respond(405, {"error": "tunnel_not_supported"})

    def do_POST(self):
        if self.path != "/v1/execute":
            self.respond(404, {"error": "not_found"})
            return
        if self.headers.get("Transfer-Encoding") is not None or len(self.headers.get_all("Content-Length", [])) != 1:
            self.respond(400, {"error": "invalid_framing"})
            return
        try:
            length = self.headers["Content-Length"]
            if not length.isascii() or not length.isdecimal():
                raise ValueError
            size = int(length)
            if not 0 < size <= 2 * 1024 * 1024:
                raise ValueError
            data = self.rfile.read(size)
            if len(data) != size:
                raise ValueError
            payload = parse_document(data)
        except (ValueError, UnicodeError):
            self.respond(400, {"error": "invalid_request"})
            return
        try:
            self.respond(200, self.server.broker.execute(payload))
        except Denied as failure:
            self.respond(403, {"error": str(failure)})
        except Exception:
            # Never echo DNS, upstream, file paths or unexpected exception data.
            self.respond(502, {"error": "outbound_failed"})


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--listen", default="0.0.0.0")
    parser.add_argument("--port", type=int, default=18160)
    parser.add_argument("--issuers", required=True)
    parser.add_argument("--state-root", required=True)
    args = parser.parse_args()
    # Two reader workers wait for their reads; see PublicReader.
    reader = PublicReader(warm=2)
    reader.refill_later()
    broker = Broker(ReleasePolicy({}, issuer_loader=lambda: load_issuers(args.issuers)), args.state_root,
                    reader=reader)
    try:
        Server((args.listen, args.port), broker).serve_forever()
    finally:
        broker.close()
        reader.close()


if __name__ == "__main__":
    main()
