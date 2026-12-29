"""Generate the public project site with only the Python standard library."""
from pathlib import Path
from chinese import translated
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
             table, '<p>'+link("benchmarks/","Explore the benchmark results")+'</p>',
             section("Start with HTTP", f'Install a {link(REPO+"#quick-start","supported compiler and CMake")}, then build the parser and routing tests. Follow the {http} for a complete request and response.'), sample(build))
pages[""] = home
zh = translated(guide, section, source, link, sample, PR, RESULT, table, build)


def protocol(slug, switches, target, example, doc, en, cn):
    flags = " ".join(f"-DCNETMOD_ENABLE_{x}=ON" for x in switches.split())
    command = sample(f"cmake -S . -B build-{slug} {flags} -DCNETMOD_BUILD_TESTS=ON\n"
                     f"cmake --build build-{slug} --target {target}\n"
                     f"ctest --test-dir build-{slug} -R '^{target}$' --output-on-failure")
    for library, text, language in [(pages, en, "en"), (zh, cn, "zh")]:
        title, intro, first, second, details = text
        cn_page = language == "zh"
        refs = [source(example, "示例代码" if cn_page else "Working example"),
                source(doc.format(lang=language), "接口指南" if cn_page else "API guide"),
                source(f"testing/tests/{target}.cpp", "测试源码" if cn_page else "Test source")]
        library[slug] = guide(title, intro, section(first, second), command,
                              section("验收要点" if cn_page else "What to verify", details),
                              '<p>' + ' · '.join(refs) + '</p>')


protocol("grpc", "HTTP GRPC", "test_grpc", "examples/grpc/security_interceptor.cpp",
         "skill/protocols/grpc.md",
         ("C++23 gRPC services over HTTP/2",
          "Build a gRPC service with cnetmod and test authentication, unary requests and stream cancellation.",
          "Enable both HTTP and gRPC",
          "The gRPC module uses the HTTP/2 transport. Enable both components in the same build tree, then import cnetmod.protocol.grpc in the service. The interceptor example shows where authentication runs.",
          f'Use a deadline and cancel an active stream. Confirm that the handler stops and releases its resources. The {link(PR+"8004152051","unary TLS run")} reached 7,343,896 requests/s at 256 connections. Measure streaming separately with realistic message sizes.'),
         ("C++23 gRPC 服务与 HTTP/2",
          "配置 cnetmod 的 gRPC 模块，验证认证拦截器、一元调用和流式请求取消。",
          "为什么要同时启用 HTTP？",
          "gRPC 模块使用 HTTP/2 传输，因此同一构建目录需要同时启用 HTTP 和 gRPC。服务中导入 cnetmod.protocol.grpc，认证入口可参考下方拦截器示例。",
          f'配置截止时间并取消正在传输的请求，确认处理函数退出并释放资源。{link(PR+"8004152051","一元 TLS 测试")}在 256 个连接下每秒处理 7,343,896 次请求。评估流式调用时请使用业务消息大小单独压测。'))
protocol("mqtt", "HTTP WEBSOCKET MQTT", "test_mqtt", "examples/mqtt/mqtt_demo.cpp",
         "docs/{lang}/protocols/mqtt.md",
         ("MQTT broker and client in C++23",
          "Build MQTT 3.1.1 and 5.0 components for device messaging and test subscription recovery.",
          "Configure the broker",
          "The MQTT component depends on HTTP and WebSocket in this build. Enable all three even when the first clients use TCP. Begin with one publisher and one subscriber on a dedicated topic.",
          "Publish a retained value before the subscriber connects. Check that it receives the latest value. Disconnect during QoS 1 delivery and verify that consumers tolerate duplicates. Record fan-out, payload bytes and QoS with every throughput figure."),
         ("C++23 MQTT Broker 与客户端",
          "构建 MQTT 3.1.1 和 5.0 组件，为物联网设备验证订阅恢复、保留消息与重复投递。",
          "构建 MQTT 需要哪些组件？",
          "当前构建配置中 MQTT 依赖 HTTP 和 WebSocket，即使设备通过 TCP 接入也要启用三项。先用一个发布端和一个订阅端测试独立主题。",
          "在订阅端连接前发布一条保留消息，确认新订阅端能收到最近的值。再在 QoS 1 投递期间断开连接，验证消费者可处理重复消息。对比吞吐量时同时记录订阅者数量、消息大小和 QoS。"))
protocol("redis", "REDIS", "test_redis", "examples/redis/redis_pool.cpp",
         "docs/{lang}/protocols/redis.md",
         ("Async Redis connection pools in C++23",
          "Connect a coroutine-based C++ service to Redis and separate pool wait time from command latency.",
          "Start with a small pool",
          "Build the Redis tests and inspect the connection pool example. For a local exercise, start a dedicated Redis instance on localhost port 6379. Keep pool size fixed while increasing concurrent tasks.",
          "Record how long a task waits for a connection and how long Redis takes to answer. Cancel a waiting task, then check that the next task can borrow a connection. Use a separate test database for write tests."),
         ("C++23 异步 Redis 连接池",
          "在协程服务中接入 Redis，分别测量等待连接和执行命令的耗时。",
          "从小连接池开始",
          "先构建 Redis 测试，再阅读连接池示例。本地练习使用独立 Redis 实例，默认地址为 127.0.0.1:6379。保持池大小不变，逐步增大并发任务数。",
          "分别记录借用连接的等待时间和 Redis 响应时间。取消一个正在等待的任务，再确认下一个任务仍然能获得连接。写入测试请使用独立测试库。"))

template = Template((HERE / "page.html").read_text(encoding="utf8"))
OUT.mkdir(parents=True, exist_ok=True)
if pages.keys() != zh.keys():
    raise ValueError("Language editions must cover the same pages")
urls = {}
groups = [("Guides", "开发指南", ["benchmarks", "http3", "websocket", "grpc", "mqtt", "redis",
                              "million-connections", "ai-development"]),
          ("Comparisons", "框架对比", [k for k in pages if k.startswith("vs/")])]


def route(slug, chinese):
    return ("zh/" if chinese else "") + (slug + "/" if slug else "")


def render(slug, library, chinese):
    def tr(en, cn):
        return cn if chinese else en

    title, description, content = library[slug]
    path = route(slug, chinese)
    prefix = "../" * len(Path(path).parts) or "./"
    dest = OUT / path
    dest.mkdir(parents=True, exist_ok=True)
    url = BASE + path
    urls[url] = title
    lang = tr("en", "zh-Hans")
    alts = {"en": BASE + route(slug, False), "zh-Hans": BASE + route(slug, True),
            "x-default": BASE + route(slug, False)}
    alternates = "\n".join(f'<link rel="alternate" hreflang="{key}" href="{href}">'
                           for key, href in alts.items())
    meta = {"@context": "https://schema.org", "@type": "WebPage", "name": title,
            "url": url, "description": description, "inLanguage": lang,
            "isPartOf": {"@type": "WebSite", "name": "cnetmod", "url": BASE},
            "about": {"@type": "SoftwareSourceCode", "@id": BASE + "#project",
                      "name": "cnetmod", "codeRepository": REPO,
                      "programmingLanguage": "C++23", "license": "https://opensource.org/license/mit",
                      "version": VERSION}}
    menu = ""
    for en, cn, group in groups:
        menu += f'<div><h3>{tr(en, cn)}</h3>'
        for key in group:
            label = library[key][0].removeprefix("cnetmod vs ")
            if key.startswith("vs/"):
                label = pages[key][0].removeprefix("cnetmod vs ")
            menu += link(prefix + route(key, chinese), label) if key != slug else f'<strong>{label}</strong>'
        menu += '</div>'
    html = template.substitute(
        title=escape(title), description=escape(description), url=url, data=json.dumps(meta),
        prefix=prefix, menu=menu, content=content, lang=lang, alternates=alternates,
        ogtype="article" if slug else "website", locale=tr("en_US", "zh_CN"),
        home=prefix + route("", chinese), bench=prefix + route("benchmarks", chinese),
        other=prefix + route(slug, not chinese), otherlang=tr("zh-Hans", "en"),
        switch=tr("中文", "English"), guides=tr("Guides", "开发指南"),
        benchlabel=tr("Benchmarks", "性能测试"), start=tr(REPO+"#quick-start", SOURCE+"README_zh.md#快速开始"),
        go=tr("Get started", "快速开始"), release=tr("Releases", "版本下载"),
        license=tr("MIT License", "MIT 许可证"), cite=tr("Cite this project", "引用项目"),
        version=VERSION, mode="inside" if slug else "home", repo=REPO)
    (dest / "index.html").write_text(html, encoding="utf8")


for slug in pages:
    render(slug, pages, False)
    render(slug, zh, True)
for asset in ["style.css", "streams.svg", "mark.svg"]:
    (OUT / asset).write_bytes((HERE / asset).read_bytes())
(OUT / "robots.txt").write_text(f"User-agent: *\nAllow: /\n\nSitemap: {BASE}sitemap.xml\n")
(OUT / "sitemap.xml").write_text('<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9">\n'
    + "".join(f'<url><loc>{url}</loc></url>\n' for url in urls) + "</urlset>\n")
(OUT / "llms.txt").write_text((ROOT / "llms.txt").read_text(encoding="utf8") + "\n## Guides and comparisons\n"
    + "".join(f'- [{title}]({url})\n' for url, title in urls.items()), encoding="utf8")
