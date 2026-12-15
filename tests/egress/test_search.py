"""Broker web search tests with recorded provider responses (no network).

The fixtures in fixtures/search are real Bing News RSS, Wikipedia search API
and Bing web RSS responses of 2026-12-15, cut to 3 items. Bing web RSS then
returned pages that do not match the query (lms.umb.sk, bazos.sk).
"""

import json
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "runtime/egress"))
sys.path.insert(0, str(ROOT / "tests/egress"))
from policy import Denied, ReleasePolicy
from search import merge, query_language, query_terms, web_requests
from server import Broker
from transport import Document
from test_outbound import ISSUERS, permit

FIXTURES = Path(__file__).resolve().parent / "fixtures/search"
PROVIDERS = (("https://www.bing.com/news/search?", "bing_news.xml"),
             (".wikipedia.org/w/api.php?", "wikipedia.json"),
             ("https://www.bing.com/search?", "bing_web.xml"))


class Reader:
    """Serve one recorded case. A provider in `fail` raises, one in `bodies` returns those bytes."""

    def __init__(self, case, fail=(), bodies=None, before=None):
        self.case, self.fail, self.bodies, self.before, self.hits = case, set(fail), bodies or {}, before, []

    def get(self, url, control=None):
        self.hits.append(url)
        if self.before is not None:
            self.before(url)
        for marker, name in PROVIDERS:
            if marker in url:
                if name in self.fail:
                    raise Denied("upstream_status")
                if name in self.bodies:
                    return Document(url, "text/plain", self.bodies[name])
                return Document(url, "text/plain", (FIXTURES / self.case / name).read_bytes())
        return Document(url, "text/plain", b"synthetic public page")


class SearchBrokerTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()

    def tearDown(self):
        self.temp.cleanup()

    def search(self, reader, query, limit=10):
        self.broker = Broker(ReleasePolicy(ISSUERS), self.temp.name, reader)
        try:
            operation = {"kind": "public.search", "query": query, "searchKind": "web", "limit": limit}
            self.proof = permit(operation)
            return self.broker.execute({"authorization": self.proof, "operation": operation})
        finally:
            self.broker.close()

    def audit(self):
        return [json.loads(line) for line in (Path(self.temp.name) / "audit.jsonl").read_text().splitlines()]

    def test_english_news_query_returns_articles_and_drops_unrelated_pages(self):
        reader = Reader("artemis_en")
        result = self.search(reader, "Artemis II mission latest news")
        urls = [row["url"] for row in result["results"]]
        self.assertCountEqual(reader.hits, [
            "https://www.bing.com/news/search?q=Artemis+II+mission+latest+news&format=rss&setmkt=en-US&setlang=en&cc=US",
            "https://en.wikipedia.org/w/api.php?action=query&list=search&srsearch=Artemis+II+mission+latest+news"
            "&srlimit=10&srprop=snippet&format=json&formatversion=2&utf8=1",
            "https://www.bing.com/search?format=rss&q=Artemis+II+mission+latest+news"])
        # News and Wikipedia rows in turn. Bing web RSS gave only lms.umb.sk
        # pages for this query; none of them is used.
        self.assertEqual(urls, [
            "https://www.msn.com/en-ca/science/astronomy/"
            "nasa-s-artemis-ii-rocket-tore-a-3-100-mile-hole-in-earth-s-upper-atmosphere/ar-AA2jwUvk",
            "https://en.wikipedia.org/wiki/List_of_Starship_launches",
            "https://www.nytimes.com/2026/12/13/science/artemis-ii-moon-science-results.html",
            "https://en.wikipedia.org/wiki/List_of_missions_to_the_Moon",
            "https://phys.org/news/2026-12-nasa-volunteers-tracked-artemis-ii.html",
            "https://en.wikipedia.org/wiki/NASA"])
        self.assertEqual(result["results"][2]["published"], "Sun, 13 Dec 2026 02:00:00 GMT")
        self.assertNotIn("published", result["results"][1])
        for row in result["results"]:
            self.assertNotIn("<span", row["snippet"])
            self.assertIn("readAuthorization", row)
        self.assertEqual((result["backend"], result["failedProviders"]), ("naim-egress-search", 0))
        self.assertEqual([(row["kind"], row["outcome"]) for row in self.audit()], [("public.search", "allowed")])

    def test_russian_query_uses_russian_market_and_wikipedia(self):
        reader = Reader("canberra_ru")
        result = self.search(reader, "столица Австралии", limit=5)
        news = [url for url in reader.hits if url.startswith("https://www.bing.com/news/search?")]
        self.assertEqual(len(news), 1)
        self.assertIn("&setmkt=ru-RU&setlang=ru&cc=RU", news[0])
        self.assertEqual(len([url for url in reader.hits if url.startswith("https://ru.wikipedia.org/w/api.php?")]), 1)
        urls = [row["url"] for row in result["results"]]
        self.assertEqual(len(urls), 5)
        self.assertEqual(urls[1], "https://ru.wikipedia.org/wiki/%D0%9A%D0%B0%D0%BD%D0%B1%D0%B5%D1%80%D1%80%D0%B0")
        self.assertEqual(result["results"][1]["title"], "Канберра")
        # Bing web RSS gave only bazos.sk advertisements for this query.
        self.assertFalse([url for url in urls if "bazos.sk" in url])

    def test_failed_or_invalid_provider_is_skipped(self):
        for reader in (Reader("canberra_ru", fail={"bing_news.xml"}),
                       Reader("canberra_ru", bodies={"bing_news.xml": b"<html>challenge</html"})):
            with self.subTest(reader=reader.fail or reader.bodies):
                result = self.search(reader, "столица Австралии", limit=3)
                self.assertEqual((len(reader.hits), result["failedProviders"]), (3, 1))
                self.assertEqual(self.audit()[-1]["outcome"], "allowed")
                self.assertEqual([row["title"] for row in result["results"]],
                                 ["Канберра", "Столица", "Список государств и зависимых территорий Австралии и Океании"])

    def test_search_fails_only_when_every_provider_fails(self):
        reader = Reader("canberra_ru", fail={name for _, name in PROVIDERS})
        with self.assertRaisesRegex(Denied, "upstream_status"):
            self.search(reader, "столица Австралии")
        self.assertEqual(len(reader.hits), 3)
        self.assertEqual([(row["kind"], row["outcome"]) for row in self.audit()], [("public.search", "upstream_status")])

    def test_rows_are_public_exact_and_bounded(self):
        long = "Artemis " * 400
        news = ("<rss><channel>"
                "<item><link>http://www.bing.com/news/apiclick.aspx?ref=FexRss&amp;tid=1</link><title>Artemis no url</title></item>"
                "<item><link>http://www.bing.com/news/apiclick.aspx?url=http%3a%2f%2f127.0.0.1%2fa</link><title>Artemis local</title></item>"
                f"<item><link>http://www.bing.com/news/apiclick.aspx?url=https%3a%2f%2fexample.com%2fa%3fid%3d1</link>"
                f"<title>{long}</title><description>{long}</description><pubDate>{long}</pubDate></item>"
                "</channel></rss>").encode()
        reader = Reader("artemis_en", bodies={"bing_news.xml": news, "wikipedia.json": b'{"query":{"search":[]}}',
                                              "bing_web.xml": b"<rss><channel/></rss>"})
        result = self.search(reader, "Artemis")
        self.assertEqual([row["url"] for row in result["results"]], ["https://example.com/a?id=1"])
        row = result["results"][0]
        self.assertEqual((len(row["title"]), len(row["snippet"]), len(row["published"])), (300, 1200, 64))


    def test_query_without_topic_terms_does_not_use_bing_web_rows(self):
        result = self.search(Reader("canberra_ru"), "latest news")
        urls = [row["url"] for row in result["results"]]
        self.assertEqual(len(urls), 6)
        self.assertFalse([url for url in urls if "bazos.sk" in url])

    def test_revocation_during_the_parallel_reads_stops_the_search(self):
        def revoke(url):
            if "/news/search?" in url:
                self.broker.execute({"authorization": self.proof, "operation": {"kind": "public.revoke"}})
        reader = Reader("artemis_en", before=revoke)
        with self.assertRaisesRegex(Denied, "release_cancelled"):
            self.search(reader, "Artemis II mission latest news")
        self.assertEqual(self.audit()[-1]["outcome"], "release_cancelled")

    def test_title_and_click_urls_cannot_change_host_path_or_query(self):
        wikipedia = json.dumps({"query": {"search": [{"title": "Artemis/../x?y=1#z", "snippet": "Artemis"}]}}).encode()
        news = (b"<rss><channel><item><link>http://bing.com.evil.example/news/apiclick.aspx?url=https%3a%2f%2fexample.com%2f"
                b"</link><title>Artemis</title></item></channel></rss>")
        reader = Reader("artemis_en", bodies={"bing_news.xml": news, "wikipedia.json": wikipedia})
        urls = [row["url"] for row in self.search(reader, "Artemis")["results"]]
        self.assertEqual(urls, ["http://bing.com.evil.example/news/apiclick.aspx?url=https%3a%2f%2fexample.com%2f",
                                "https://en.wikipedia.org/wiki/Artemis%2F..%2Fx%3Fy%3D1%23z"])


class SearchUnitTests(unittest.TestCase):
    def test_query_language_selects_only_the_market(self):
        self.assertEqual(query_language("новости Artemis II"), "ru")
        self.assertEqual(query_language("Artemis II news"), "en")
        url = web_requests("новости Artemis II")[0].url
        self.assertIn("q=%D0%BD%D0%BE%D0%B2%D0%BE%D1%81%D1%82%D0%B8+Artemis+II", url)

    def test_query_terms_ignore_question_and_news_words(self):
        self.assertEqual(query_terms("What is the latest news about Artemis II?"), {"artem"})
        self.assertEqual(query_terms("курс рубля новости"), {"кур", "руб"})
        self.assertEqual(query_terms("latest news"), frozenset())

    def test_merge_takes_providers_in_turn_and_needs_terms_for_bing_web(self):
        def row(name):
            return {"url": f"https://example.com/{name}", "title": name, "snippet": ""}
        rows = [([row("news-1"), row("news-2")], False), ([row("wiki-1")], False), ([row("web-1")], True)]
        self.assertEqual([r["title"] for r in merge("latest news", rows)], ["news-1", "wiki-1", "news-2"])
        self.assertEqual([r["title"] for r in merge("wiki web", rows)], ["wiki-1", "web-1"])

if __name__ == "__main__":
    unittest.main()
