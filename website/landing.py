"""The two route previews mirror examples/http/hight_http.cpp."""
from html import escape
from pathlib import Path


def landing(zh, repo, version, result):
    def t(en, cn):
        return cn if zh else en

    src = repo + "/blob/main/examples/http/hight_http.cpp"
    start = repo + "/blob/main/docs/" + t("en", "zh") + "/getting-started.md"
    headline = t("From one request<br>to a million<br>connections.", "从一次请求<br>到百万长连接")
    description = t("Follow the number 42 from a URL to a JSON response in C++23. Then see how much memory a million open connections take.",
                    "用 C++23 协程把 URL 里的 42 变成一行 JSON。再看看，连接数涨到一百万时，内存花在哪儿。")
    demo = Path(__file__).resolve().parents[1] / "examples/http/hight_http.cpp"
    source = demo.read_text(encoding="utf8")

    def snippet(method, path, body):
        assert f'router.{method}("{path}"' in source
        return f"""<pre><code>router.<b>{method}</b>(<i>"{path}"</i>,
  [](<em>http::request_context</em>&amp; ctx)
    -&gt; cn::<em>task</em>&lt;void&gt; {{
{body}
    <strong>co_return</strong>;
  }});</code></pre>"""

    get = snippet("get", "/api/users/:id", '''    <strong>auto</strong> id = ctx.<b>param</b>(<i>"id"</i>);
    ctx.<b>json</b>(http::status::ok, std::format(
      <i>R"({{"id":{},"name":"User_{}"}})"</i>,
      id, id));''')
    post = snippet("post", "/api/echo", '''    ctx.<b>text</b>(http::status::ok,
      std::format(<i>"Echo: {}"</i>, ctx.<b>body</b>()));''')
    commands = """git clone --recursive https://github.com/banderzhm/cnetmod.git
cd cnetmod
cmake -S . -B build -G Ninja -DCMAKE_CXX_COMPILER=clang++ -DCNETMOD_ENABLE_HTTP=ON -DCNETMOD_BUILD_EXAMPLES=ON -DCNETMOD_USE_MIMALLOC=OFF
cmake --build build --target example_hight_http
./build/examples/http/example_hight_http"""
    stories = [
        ("million-connections", "4.48 KiB", t("How much memory does one connection cost?", "先算清每条连接的内存开销"),
         t("Divide 4,378.9 MiB by a million connections. Then account for the memory outside the process.", "进程用了 4,378.9 MiB，平均每条连接约 4.48 KiB。给机器配内存时，还得算上内核套接字和业务会话。")),
        ("http3", "8.8×", t("Why do two HTTP/3 tests differ by 8.8×?", "同样是 HTTP/3，为什么能差 8.8 倍？"),
         t("At 64 connections the baseline handled 9.32 million requests per second. Serving files brought that to 1.06 million.", "同样开 64 个连接，基础请求每秒 932 万次，换成静态文件就成了 106 万次。哪一个更接近你的服务？")),
        ("vs/boost-beast", "499 MiB", t("Would you trade memory for more requests?", "用更多内存换吞吐量，值吗？"),
         t("The Beast reference process used 55 MiB. The cnetmod entry used 499 MiB. Compare throughput and the two server designs.", "在 4,096 个连接下，Beast 参考实现占用 55 MiB，cnetmod 占用 499 MiB。把吞吐量和线程模型放在一起看，才好做决定。")),
    ]
    features = "".join(f'<a class="story" href="{slug}/"><span>{value}</span><div><h3>{q}</h3><p>{a}</p></div><b aria-hidden="true">↗</b></a>'
                      for slug, value, q, a in stories)
    return f'''
<section class="intro"><div class="wrap stage">
<div class="pitch">
<a class="version" href="{repo}/releases">cnetmod v{version} <span>·</span> MIT</a>
<h1>{headline}</h1><p>{description}</p>
<div class="actions"><a href="#run">{t("Run the example","跑通这个示例")}</a><a href="benchmarks/">{t("Explore benchmarks","看性能实测")} ↗</a></div>
</div>
<div class="lab">
<div class="switches"><input type="radio" name="route" id="get" checked><label for="get">GET <small>/api/users</small></label>
<input type="radio" name="route" id="post"><label for="post">POST <small>/api/echo</small></label>
<a href="{src}#L200">hight_http.cpp ↗</a></div>
<div class="get"><div class="request"><b>GET</b> /api/users/<mark>42</mark></div>{get}
<div class="reply"><b>200 OK</b><code>{{"id":42,"name":"User_42"}}</code></div></div>
<div class="post"><div class="request"><b>POST</b> /api/echo <mark>Hello cnetmod!</mark></div>{post}
<div class="reply"><b>200 OK</b><code>Echo: Hello cnetmod!</code></div></div>
</div></div>
<div class="wrap hint">{t("Local preview · Switch GET and POST to trace each response.","本地预览 · 切换 GET 和 POST，对照请求、处理函数和返回值。")}</div>
</section>
<div class="wrap reading">
<div class="proof"><a href="{result}">HttpArena ↗</a><span>{t("First in all seven protocol families in the December 29, 2026 composite snapshot of PR #2117.","2026 年 12 月 29 日，cnetmod 在 PR #2117 的默认复合榜上拿下七项第一。")}</span></div>
<h2>{t("What changes under load?", "你的服务，应该看哪项测试？")}</h2>
{features}
<section id="run"><div><h2>{t("Try both routes locally", "在本机跑通两条路由")}</h2>
<p>{t("Use Linux with Clang, libc++ and Ninja. The example starts a server on port 19080 and sends its own requests. Look for User_42 and Echo in the output.", "在 Linux 上准备好 Clang、libc++ 和 Ninja。示例会监听本机 19080 端口，自动发起请求。在输出里找 User_42 和 Echo，就能对照上面的两条路由。")}</p>
<a href="{start}">{t("Set up the toolchain","配置编译环境")}</a> · <a href="{src}">{t("Full source","完整源码")}</a></div>
<pre><code>{escape(commands)}</code></pre></section>
<h2 id="guides">{t("Pick your next integration", "你的服务还需要什么？")}</h2>
</div>'''
