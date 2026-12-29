"""Generate the public project site with only the Python standard library."""
from pathlib import Path
from html import escape
from string import Template
import json
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
OUT = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "_site"
BASE = "https://banderzhm.github.io/cnetmod/"
REPO = "https://github.com/banderzhm/cnetmod"
SOURCE = REPO + "/blob/main/"
VERSION = (ROOT / "VERSION").read_text().strip()
PR = "https://github.com/http-arena/HttpArena/pull/2117#issuecomment-"
RESULT = PR + "8169158692"


def link(url, label):
    return f'<a href="{escape(url)}">{escape(label)}</a>'


def source(path, title):
    assert (ROOT / path).is_file(), path
    return link(SOURCE + path, title)


def sample(code):
    return "<pre><code>" + escape(code) + "</code></pre>"


def section(title, content):
    return f"<h2>{escape(title)}</h2><p>{content}</p>"


def guide(name, intro, *parts):
    return name, intro, "\n".join(parts)


scores = [
    ("HTTP/1.1", "6,788.8", 55), ("HTTP/2", "2,949.0", 23),
    ("HTTP/3", "2,000.0", 12), ("WebSocket", "3,000.0", 24),
    ("gRPC", "2,000.0", 8), ("Gateway", "3,000.0", 5), ("Database", "2,000.0", 8),
]
table = ('<table><thead><tr><th>Protocol family</th><th>Score</th><th>Rank</th></tr></thead><tbody>'
         + "".join(f'<tr><th scope="row">{k}</th><td>{v}</td><td>1 of {n}</td></tr>'
                   for k, v, n in scores) + '</tbody></table>')

snapshot = (f'In the {link(RESULT, "December 29, 2026 HttpArena snapshot")}, cnetmod ranked first '
            'in all seven protocol families in the default composite view of PR #2117.')
http = source("examples/http/http_demo.cpp", "HTTP server and client example")
ws = source("examples/websocket/multicore_ws.cpp", "multicore WebSocket example")
build = """git clone --recursive https://github.com/banderzhm/cnetmod.git
cd cnetmod
cmake -S . -B build -DCNETMOD_ENABLE_HTTP=ON -DCNETMOD_BUILD_TESTS=ON
cmake --build build --target test_http_parser test_http_router
ctest --test-dir build -R '^(test_http_parser|test_http_router)$' --output-on-failure"""
pages = {
    "benchmarks": guide("HttpArena benchmark results",
        "Compare seven composite ranks and trace the individual HTTP, WebSocket and gRPC workloads to the original runs.",
        f'<p>{snapshot}</p>', table,
        section("What the scores measure", "These are per-family scores on a 64-core AMD Ryzen Threadripper PRO 3995WX. Each family has its own workloads and entry count. A score of 2,000 in HTTP/3 cannot be compared with 6,788.8 in HTTP/1.1. The snapshot combines multiple runs and can differ from the live leaderboard."),
        section("Throughput by workload", f'The {link(RESULT,"HTTP/1.1 baseline")} reached 4,323,166 requests/s at 4,096 connections. With 32,000 connections the {link(PR+"8154277972","async workload")} handled 2,910,396 requests/s. The {link(PR+"8004152051","gRPC unary TLS run")} recorded 7,343,896 requests/s at 256 connections.'),
        section("What to reproduce", "Keep connection count, TLS mode, payload, pipeline depth and CPU placement fixed. Record throughput alongside memory, CPU time, errors and p99 latency. Repeat the run before attributing small changes to code.")),
    "http3": guide("HTTP/3 over QUIC in C++23",
        "Enable the HTTP and QUIC modules together, then measure a small response and a static file separately.",
        section("Configure the transport", f'Use the bundled BoringSSL provider with QUIC support. Check the {source("skill/http/http3-quic.md","HTTP/3 build guide")} for certificate and transport settings.'),
        sample("cmake -S . -B build -DCNETMOD_ENABLE_HTTP=ON -DCNETMOD_ENABLE_QUIC=ON -DCNETMOD_ENABLE_BORINGSSL_QUIC=ON -DCNETMOD_BUILD_TESTS=ON\ncmake --build build --target test_http3_frame\nctest --test-dir build -R '^test_http3_frame$' --output-on-failure"),
        section("How fast is the static file path?", f'At 64 connections, {link(PR+"8143324206","HttpArena measured")} 9,317,646 requests/s for baseline-h3 and 1,059,173 for static-h3. A file server should use the second workload as its starting point. Read the {source("src/protocol/http/v3/static_files.cpp","static response implementation")} to see how cached headers and payloads are reused.')),
    "websocket": guide("WebSocket servers in C++23",
        "Choose the right test for a chat server, a market feed or a stream of batched messages.",
        section("Echo versus pipeline", f'The {link(PR+"8148082215","4,096-connection run")} recorded 4,506,062 messages/s for echo and 68,523,913 messages/s for pipelined echo. Pipelining allows more outstanding work. Use the ordinary echo figure when clients wait for each reply.'),
        section("Build a representative test", f'Start from the {ws}. Set a maximum outbound queue per connection and include slow readers. Measure the time from enqueue to delivery and the number of messages dropped when queues fill.'),
        section("Test protocol behavior", f'The {source("testing/tests/test_websocket_frame.cpp","frame tests")} cover wire handling. For HTTP upgrades start with the {source("examples/http/websocket_upgrade_demo.cpp","upgrade example")}.')),
    "million-connections": guide("One million HTTP connections",
        "A capacity test for persistent connections has a different goal from a peak request-rate test.",
        section("Measured at one million connections", f'The {link(PR+"8152526781","connections-1m run")} reported 249,956 requests/s with p99 of 69 µs and p99.9 of 99 µs. Process memory reached 4,378.9 MiB. This was a rate-controlled HTTP workload.'),
        section("Size the host", "Dividing the reported memory by the connection count gives about 4.48 KiB per connection. Budget separately for kernel socket memory, TLS state, queues and your own session data. Recheck file descriptor limits on the server and the client."),
        section("Check distribution", f'Compare worker utilization with and without explicit CPU affinity. The {source("src/executor/server_context_impl.cpp","worker implementation")} selects the next event loop and applies configured CPU placement.')),
    "ai-development": guide("AI-assisted C++23 development",
        "Give a coding agent the module imports, a working example and a test command for one small change.",
        section("Start with a narrow change", f'Read the {link(SOURCE+"llms.txt","project index")} and {source("skill/http/http-server.md","HTTP conventions")}. Open the {http} and the {source("testing/tests/test_http_router.cpp","router tests")} before adding an endpoint.'),
        section("Example task", "Add GET /health returning status 200 and a short JSON response. Match the handler signature used in this checkout. Test the success case, an unknown path and a wrong method. Report the build command and each test result."),
        section("Verify the change", "On Linux with a configured C++23 Modules toolchain, build the relevant tests from the repository root. Add an endpoint test for the new handler alongside these regression checks."), sample(build)),
}

pages.update({
    "vs/boost-asio": guide("cnetmod vs Boost.Asio",
        "Compare a C++23 service framework with an asynchronous I/O library before planning a migration.",
        section("Who owns the event loop?", f'{link("https://github.com/boostorg/asio","Boost.Asio")} lets applications choose executors and organize one or more I/O contexts. cnetmod’s server context provides a worker loop per thread. CPU affinity is optional. Review the {source("src/executor/pool.cppm","worker options")} against your threading requirements.'),
        section("When to keep Asio", "A service that already uses custom executors, strand ordering or Asio-based protocol clients has a concrete integration cost. Document the ordering guarantee of each strand and the cancellation path for each operation before migrating."),
        section("When to try cnetmod", f'For a new gateway with HTTP/3 and database calls, prototype one route with the {http}. Test client disconnects during a database call and shutdown with outstanding requests.')),
    "vs/boost-beast": guide("cnetmod vs Boost.Beast",
        "Two HttpArena HTTP/1.1 implementations at 4,096 connections show how much the server design can matter.",
        section("What was measured?", f'The {link("https://github.com/http-arena/HttpArena/pull/2139#issuecomment-8098230718","Beast reference server")} recorded 136,074 requests/s. The {link(RESULT,"cnetmod run")} recorded 4,323,166 requests/s. Reported process memory was 55 MiB and 499 MiB respectively.'),
        section("What can you infer?", f'These separate runs compare complete servers. The {link("https://github.com/http-arena/HttpArena/blob/main/frameworks/beast-baseline/main.cxx","reference implementation")} uses a shared io_context and per-connection strands. The numbers cannot isolate parser overhead or predict performance with a different executor layout.'),
        section("Evaluate a migration", f'Keep {link("https://github.com/boostorg/beast","Beast")} in the comparison if you depend on custom streams. Replay the same headers, body sizes, connection reuse and TLS settings with both servers. Check peak memory as well as latency.')),
    "vs/drogon": guide("cnetmod vs Drogon",
        "Compare application code and deployment requirements for a database-backed C++ API.",
        section("Start with an endpoint", f'Use one authenticated route that reads a row and returns JSON. In {link("https://github.com/drogonframework/drogon","Drogon")}, follow the controller and ORM conventions your team already uses. In cnetmod, map parameters with {source("skill/http/http-extractors.md","typed extractors")} and review the {source("docs/en/advanced/orm-guide.md","ORM guide")}.'),
        section("Check failure behavior", "Repeat the test with an exhausted connection pool, a missing row and an interrupted request. Compare timeouts, error mapping and query cancellation. A plaintext benchmark alone will miss those costs."),
        section("Choose a deployment path", "Existing Drogon controllers and generated models favor reuse. A new gateway that also terminates QUIC can evaluate cnetmod’s HTTP/3 component alongside its SQL driver. Validate C++23 module support on each build host.")),
    "vs/seastar": guide("cnetmod vs Seastar",
        "Both designs distribute work across cores. The key question is how your application owns and moves state.",
        section("Map requests to state", f'{link("https://seastar.io/","Seastar")} organizes work around per-core shards. An application can route a key to the shard that owns its data. In cnetmod, a connection can be assigned to a worker independently of the keys it will request. Read the {source("src/executor/server_context_impl.cpp","worker selection code")}.'),
        section("Compare two workloads", "First use short stateless HTTP requests. Then repeat with a skewed key distribution and cross-worker updates. Record queue depth and tail latency on the busiest core. Aggregate throughput can hide a hot shard."),
        section("Choose by ownership model", "For a sharded storage service, prototype the data placement first. For a cross-platform API, test cnetmod’s protocol handlers and database clients on each target OS.")),
})

home = guide("C++23 networking for servers and gateways",
             "Build HTTP/3, WebSocket and gRPC services on one coroutine runtime for Linux, Windows and macOS.",
             f'<h2>Seven protocol families. Seven first places.</h2><p>{snapshot}</p>',
             table, '<p>'+link("benchmarks/index.html","Explore the benchmark results")+'</p>',
             section("Start with HTTP", f'Install a {link(REPO+"#quick-start","supported compiler and CMake")}, then build the parser and routing tests. Follow the {http} for a complete request and response.'), sample(build))
pages[""] = home
template = Template((HERE / "page.html").read_text(encoding="utf8"))
OUT.mkdir(parents=True, exist_ok=True)
for slug, (title, description, content) in pages.items():
    prefix = "../" * len(Path(slug).parts)
    dest = OUT / slug
    dest.mkdir(parents=True, exist_ok=True)
    url = BASE + (slug + "/" if slug else "")
    meta = {"@context": "https://schema.org", "@type": "WebPage", "name": title,
            "url": url, "description": description, "about": {
                "@type": "SoftwareSourceCode", "name": "cnetmod", "codeRepository": REPO,
                "programmingLanguage": "C++23", "license": "https://opensource.org/license/mit",
                "version": VERSION}}
    menu = ""
    for heading, group in [("Guides", list(pages)[:5]), ("Comparisons", list(pages)[5:9])]:
        menu += f'<div><h3>{heading}</h3>'
        for key in group:
            label = pages[key][0].removeprefix("cnetmod vs ")
            menu += link(prefix + key + "/index.html", label) if key != slug else f'<strong>{label}</strong>'
        menu += '</div>'
    html = template.substitute(title=escape(title), description=escape(description), url=url,
                               data=json.dumps(meta), prefix=prefix, menu=menu, content=content,
                               version=VERSION, mode="inside" if slug else "home", repo=REPO)
    (dest / "index.html").write_text(html, encoding="utf8")
for asset in ["style.css", "streams.svg"]:
    (OUT / asset).write_bytes((HERE / asset).read_bytes())
(OUT / "robots.txt").write_text(f"User-agent: *\nAllow: /\n\nSitemap: {BASE}sitemap.xml\n")
(OUT / "sitemap.xml").write_text('<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9">\n'
    + "".join(f'<url><loc>{BASE}{key + "/" if key else ""}</loc></url>\n' for key in pages) + "</urlset>\n")
(OUT / "llms.txt").write_text((ROOT / "llms.txt").read_text(encoding="utf8") + "\n## Guides and comparisons\n"
    + "".join(f'- [{value[0]}]({BASE}{key}/)\n' for key, value in pages.items() if key), encoding="utf8")
