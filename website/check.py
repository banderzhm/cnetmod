"""Fail the Pages build on broken routes or inconsistent metadata."""
from html.parser import HTMLParser
from pathlib import Path
from urllib.parse import urljoin, urlparse
from xml.etree import ElementTree
import json
import sys
import re
import csv


class Tags(HTMLParser):
    def __init__(self, page):
        super().__init__()
        self.items = []
        self.active = None
        self.data = {}
        self.feed(page)
        self.close()

    def handle_starttag(self, tag, attrs):
        self.items.append((tag, dict(attrs)))
        if tag in ("title", "script", "h1"):
            self.active = tag

    def handle_endtag(self, tag):
        if tag == self.active:
            self.active = None

    def handle_data(self, data):
        if self.active:
            self.data[self.active] = self.data.get(self.active, "") + data

    def all(self, tag):
        return [attrs for name, attrs in self.items if name == tag]


root = Path(sys.argv[1])
base = "https://banderzhm.github.io/cnetmod/"
urls = [node.text for node in ElementTree.parse(root / "sitemap.xml").findall(".//{*}loc")]
assert len(set(urls)) == len(urls) > 0
pages = {urljoin(base, file.parent.relative_to(root).as_posix() + "/"):
         Tags(file.read_text(encoding="utf8")) for file in root.rglob("index.html")}
assert set(pages) == set(urls)
titles, descriptions = set(), set()
llms = (root / "llms.txt").read_text(encoding="utf8")
for url, doc in pages.items():
    lang = doc.all("html")[0]["lang"]
    assert len(doc.all("h1")) == 1 and doc.data["h1"].strip(), url
    title = doc.data["title"]
    desc, = [a["content"] for a in doc.all("meta") if a.get("name") == "description"]
    assert title not in titles and desc and desc not in descriptions, url
    titles.add(title)
    descriptions.add(desc)
    data = json.loads(doc.data["script"])
    assert data["url"] == url and data["description"] == desc and data["inLanguage"] == lang, url
    assert [a["href"] for a in doc.all("link") if a["rel"] == "canonical"] == [url], url
    alts = {a["hreflang"]: a["href"] for a in doc.all("link") if a["rel"] == "alternate"}
    assert alts[lang] == url and alts["x-default"] == alts["en"], url
    for language in ("en", "zh-Hans"):
        other = pages[alts[language]]
        assert any(a.get("hreflang") == lang and a["href"] == url for a in other.all("link")), url
    assert f"]({url})" in llms, url
    for ref in doc.all("a") + doc.all("link"):
        target = urljoin(url, ref["href"]).split("#")[0]
        if target.startswith(base):
            assert target in pages or (root / target[len(base):]).is_file(), (url, target)
        elif urlparse(target).hostname == "banderzhm.github.io":
            raise ValueError(f"Link leaves the project path: {target}")
print(f"Verified {len(pages)} pages, reciprocal translations, metadata, sitemap and internal links")


# Check local documentation links without depending on network availability.
repo = Path(__file__).resolve().parents[1]
for folder in ("docs/en", "docs/zh", "skill"):
    for file in (repo / folder).rglob("*.md"):
        body = re.sub(r"```.*?```", "", file.read_text(encoding="utf8"), flags=re.S)
        for url in re.findall(r"\]\(([^\s)]+)\)", body):
            target = urlparse(url)
            if not target.scheme and not target.netloc and target.path:
                assert (file.parent / target.path).exists(), (file, url)

runs = json.loads((root / "benchmarks/runs.json").read_text())
with (root / "benchmarks/runs.csv").open(encoding="utf8", newline="") as f:
    assert list(csv.DictReader(f)) == [{k: str(v) for k, v in row.items()} for row in runs]
assert len({row["family"] for row in runs}) == 7
for row in runs:
    assert row["connections"] > 0 and row["throughput"] > 0
    assert row["unit"] in ("msg/s", "req/s")
    assert row["source"].startswith("https://github.com/http-arena/HttpArena/pull/2117#issuecomment-")
print(f"Checked documentation paths and {len(runs)} measurements in both download formats")


for lang in ("", "zh/"):
    for slug in ("boost-asio", "boost-beast", "drogon", "seastar"):
        url = base + lang + "vs/" + slug + "/"
        doc = pages[url]
        assert len(doc.all("tr")) >= 4 and doc.all("pre"), url
        assert any("github.com" in a["href"] for a in doc.all("a")), url
