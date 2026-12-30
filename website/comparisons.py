"""Evidence and implementation notes for the four comparison pages."""
import csv
import json
from pathlib import Path
from statistics import median

HERE = Path(__file__).resolve().parent
ARENA = "https://github.com/http-arena/HttpArena/blob/0976484c106e9f56392860a16057510a89278e2c/"
BENCH = "https://github.com/banderzhm/cnetmod/tree/main/testing/bench/tcp_pair"


def comparisons(zh, section, link, source, sample, guide):
    def t(en, cn):
        return cn if zh else en

    def grid(head, rows):
        def row(values, tag):
            return "<tr>" + "".join(f"<{tag}>{v}</{tag}>" for v in values) + "</tr>"
        return ('<div class="compare"><table><thead>' + row(head, "th") + '</thead><tbody>'
                + ''.join(row(r, "td") for r in rows) + '</tbody></table></div>')

    def pair(title, en, cn):
        return section(title, t(en, cn))

    def refs(*items):
        return '<p class="refs">' + ' · '.join(items) + '</p>'

    pages = {}
    drogon = json.loads((HERE / "drogon.json").read_text())
    def stats(values):
        n, latency, mem = values
        return f'<b>{n:,}</b><br><small>{latency.replace("us"," µs")} · {mem}</small>'
    results = [[f'{k}<br><small>{duration}</small>', stats(a), stats(b)] for k,duration,a,b in drogon]
    pages["vs/drogon"] = guide(t("cnetmod vs Drogon", "cnetmod 与 Drogon 性能对比"),
        t("On the 4,096-connection HTTP baseline, cnetmod delivered 1.95× the throughput. Drogon used 350 MiB less process memory.",
          "4,096 个连接的 HTTP 基准里，cnetmod 吞吐量是 Drogon 的 1.95 倍，Drogon 的进程内存少了 350 MiB。"),
        pair(t("Nine shared workloads", "同一份榜单，九个共同项目"),
             "Each cell shows requests/s, p99 latency and process memory. The last number in each test name is the connection count. Both result files come from HttpArena main at 0976484c. The runs are separate. This comparison keeps both entries on that snapshot, so the figures differ from PR #2117.",
             "每格第一行是每秒请求数，第二行是 P99 延迟和进程内存。测试名末尾是连接数。两份记录来自 HttpArena 主分支快照 0976484c，执行时间不同。这里统一采用主榜数据，因此数值与首页引用的 PR #2117 有差异。"),
        grid([t("Workload","负载"),"cnetmod","Drogon"],results),
        refs(*[link(ARENA+"site/data/results/"+x+".json",x+".json") for x in ("cnetmod","drogon")]),
        pair(t("Why the async gap is much wider", "异步测试为什么差得更多？"),
             "At 32,000 connections the reported CPU use was 6,420% for cnetmod and 812% for Drogon. The Drogon entry schedules its delay on app().getLoop(). The cnetmod entry uses the request’s I/O context. Profile timer placement and queue depth before attributing the gap to coroutine overhead.",
             "32,000 个连接时，cnetmod 的 CPU 用量为 6,420%，Drogon 为 812%。参测代码中，Drogon 将计时器交给 app().getLoop()，cnetmod 使用当前请求的事件循环。要解释差距，先看定时任务落在哪些线程、排队多久。单凭两行吞吐量无法判断协程开销。"),
        sample("// Drogon\napp().getLoop()->runAfter(seconds, callback);\n\n// cnetmod\nco_await cn::async_sleep(request.io_ctx(), delay);"),
        refs(link(ARENA+"frameworks/drogon/main.cc","Drogon main.cc"),link(ARENA+"frameworks/cnetmod/server.cpp","cnetmod server.cpp")),
        pair(t("Choose by latency budget", "固定请求速率后，谁更合适？"),
             "Near 10,000 requests/s, p99 differed by 8 µs while Drogon used 72 MiB versus 367 MiB. For a small container already running Drogon, prototype a real endpoint before rewriting it. For compressed JSON at 4,096 connections, test cnetmod first and budget for the 1.1 GiB observed in this run.",
             "目标为每秒一万次请求时，两边 P99 只差 8 微秒，Drogon 用 72 MiB，cnetmod 用 367 MiB。若现有服务跑在小容器里，保留 Drogon 有充分理由。若瓶颈是 4,096 连接下的 JSON 压缩，则值得先试 cnetmod，同时给这轮观察到的 1.1 GiB 内存留出余量。"))

    pages["vs/boost-beast"] = guide(t("cnetmod vs Boost.Beast","cnetmod 与 Boost.Beast 性能对比"),
        t("The HTTP baseline shows a 31.8× throughput gap. At one million connections, the question changes to CPU time per request and tail latency.",
          "HTTP 基础请求的吞吐量相差 31.8 倍。换到百万连接，更值得看的是每次请求占用多少 CPU，以及最慢的那批请求要等多久。"),
        pair(t("4,096 connections, similar CPU use","4,096 条连接，CPU 用量接近"),
             "HttpArena tested a Beast reference implementation and the cnetmod PR in different sessions. These measurements apply to the two server programs, including their schedulers and request handling.",
             "HttpArena 分别测试了 Beast 参考实现和 cnetmod 的 PR 版本。两轮运行时间不同，结果包含线程调度和请求处理的全部成本。"),
        grid([t("Metric","指标"),"cnetmod","Beast"],[("req/s","4,323,166","136,074"),("CPU","6,199.0%","6,209.0%"),(t("Memory","进程内存"),"499 MiB","55 MiB")]),
        pair(t("One million connections","百万连接下的开销"),
             "Read the table separately from the baseline. The offered load differs between the two rate-controlled runs, so the achieved rates cannot establish peak throughput. Tail latency below is measured at each run’s own rate.",
             "这组数据来自限速测试。两轮目标速率不同，不能用实测速率推算峰值吞吐量。下表的尾延迟对应各自速率，和上面的基础请求也属于不同工况。"),
        grid([t("Metric","指标"),"cnetmod","Beast"],[("req/s","249,956","125,252"),("CPU / req","25.51 µs","397.74 µs"),("P99","69 µs","1,238 µs"),("P99.9","99 µs","1,491 µs"),(t("Memory","进程内存"),"4,378.9 MiB","4,780.4 MiB")]),
        refs(link("https://github.com/http-arena/HttpArena/pull/2139#issuecomment-8098230718","Beast"),link("https://github.com/http-arena/HttpArena/pull/2117#issuecomment-8169158692","cnetmod baseline"),link("https://github.com/http-arena/HttpArena/pull/2117#issuecomment-8152526781","cnetmod 1M")),
        pair(t("What happens before a response leaves?", "返回一个数字，两边分别做了什么？"),
             "The Beast entry uses a shared io_context and a strand per connection. It reads an HTTP message, prepares a string response and writes it asynchronously. The cnetmod entry registers a synchronous baseline handler. Compare the handler boundary below.",
             "Beast 参测程序使用共享 io_context，为连接创建 strand。它读取 HTTP 消息，准备字符串响应，再异步写回。cnetmod 的参测程序把基础请求注册为同步处理函数。下面摘出两边的关键调用。"),
        sample("// Beast\nres.body() = std::to_string(a + b + body_value);\nres.prepare_payload();\nres.keep_alive(req.keep_alive());\n\n// cnetmod\nroutes.get_sync(\"/baseline11\", baseline);\nroutes.post_sync(\"/baseline11\", baseline);"),
        refs(link(ARENA+"frameworks/beast-baseline/main.cxx","Beast main.cxx"),link(ARENA+"frameworks/cnetmod/server.cpp","cnetmod server.cpp")),
        pair(t("A useful control experiment","迁移前先做一个对照"),
             "Keep the Beast routes and parser. Run one io_context per worker, preserving serialized writes on every connection. Compare CPU per request, allocations and p99 at equal offered load. This isolates the scheduling change before a framework migration.",
             "保留 Beast 的路由和解析器，改成每个工作线程独立运行一个 io_context，仍保证同一连接按顺序写入。固定请求速率，记录每请求 CPU 时间、分配次数和 P99。先看只换调度方式能收回多少性能，再决定是否迁移。"))

    with (HERE.parent / "testing/bench/tcp_pair/results.csv").open(encoding="utf8") as f:
        runs = list(csv.DictReader(f))
    values = {(int(x["connections"]), int(x["round"]), x["server"]):
              int(x["roundtrips_per_second"]) for x in runs}
    assert len(values) == len(runs) == 16
    cases = [(n,s) for n in (1,64) for s in ("cn_echo","asio_echo")]
    rows = [[i, *[f"{values[n,i,s]:,}" for n,s in cases]] for i in range(1,5)]
    rows.append([t("Median","中位数"), *[f"{median(values[n,i,s] for i in range(1,5)):,.1f}" for n,s in cases]])
    pages["vs/boost-asio"] = guide(t("cnetmod vs Boost.Asio", "cnetmod 与 Boost.Asio 实测"),
        t("With a single TCP connection, Boost.Asio led by 7.6%. With 64 connections, cnetmod led by 1.4%. Both ranges overlap in this local echo test.",
          "同样回显 64 字节，单连接时 Boost.Asio 的中位吞吐量高 7.6%，64 条连接时 cnetmod 高 1.4%。两种负载下，双方成绩区间都有重叠。"),
        pair(t("One worker, one outstanding message per connection","只测 TCP，每条连接等到回包再发下一条"),
             "Each cell counts verified round trips per second. One worker ran on logical CPU 2. A Go client on CPUs 4–7 checked every 64-byte reply over loopback. Both servers used 4 KiB buffers and one event loop. Each run had one second of warm-up and three seconds of measurement. The order reversed each round.",
             "表中单位是每秒完成的回显往返次数。服务端单线程绑定逻辑 CPU 2，Go 客户端绑定 CPU 4–7，在本机回环上逐条核对 64 字节响应。两边都用一个事件循环、4 KiB 缓冲区，每次预热 1 秒、计时 3 秒，每轮交换运行顺序。"),
        grid([t("Round","轮次"),"cnetmod ×1","Asio ×1","cnetmod ×64","Asio ×64"],rows),
        pair(t("Can we call a winner?","能据此宣布谁更快吗？"),
             "No clear winner across these loads. At 64 connections, cnetmod varied from 189,836 to 203,473 round trips/s. That spread is larger than the 2,825 difference between medians. This is an end-to-end client and server test on WSL2. It excludes HTTP parsing, TLS and multicore contention.",
             "64 条连接时，cnetmod 最低 189,836 次，最高 203,473 次。这个波动已经超过双方中位数约 2,825 次的差距。测试包含 WSL2 调度、客户端和回环开销，未涉及 HTTP 解析、TLS 或多核竞争。需要评估 HTTP 时，请看单独的 Beast 对比。"),
        refs(link("../boost-beast/", "Boost.Beast / HTTP"),link(BENCH,"Benchmark source"),link(BENCH.replace("/tree/","/blob/")+"/results.csv","CSV")),
        pair(t("Where the code changes", "同一条读写循环，迁移时要改什么？"),
             "Boost.Asio returns the number of bytes read through use_awaitable. The composed async_write handles short writes. The cnetmod example checks the result and explicitly advances its write offset. Both keep the buffer alive until the write completes.",
             "Boost.Asio 通过 use_awaitable 得到读取长度，组合操作 async_write 负责写完缓冲区。cnetmod 示例检查返回值，再按实际写入长度推进偏移。两边都要等写入完成才能复用缓冲区。"),
        sample("// Boost.Asio\nauto n = co_await client.async_read_some(\n    asio::buffer(data), asio::use_awaitable);\nco_await asio::async_write(client,\n    asio::buffer(data.data(), n), asio::use_awaitable);"),
        sample("// cnetmod\nauto n = co_await cn::async_read(io, client, cn::buffer(data));\nif (!n || !*n) co_return;\nstd::size_t sent = 0;\nwhile (sent < *n) {\n    auto w = co_await cn::async_write(io, client,\n        cn::const_buffer{data.data() + sent, *n - sent});\n    if (!w || !*w) co_return;\n    sent += *w;\n}"),
        pair(t("When to keep Asio", "已有 Asio 服务值得迁移吗？"),
             "Keep Asio if raw TCP is your main workload and you already rely on strands. A strand serializes handler execution. When moving to a worker loop, test simultaneous writes, timeouts and disconnects before assuming the same ordering. Evaluate cnetmod when integrated HTTP/3, gRPC or database clients can remove application code.",
             "如果只做 TCP 转发，现有程序又依赖 strand 保证回调串行执行，这组结果不足以支持重写。若要统一 HTTP/3、gRPC 和数据库客户端，可以先迁移一条路由，验证并发写入、超时和断线时的执行顺序。"),
        refs(link("https://www.boost.org/doc/libs/latest/doc/html/boost_asio/overview/core/strands.html","Asio strands"),
             link("https://www.boost.org/doc/libs/latest/doc/html/boost_asio/overview/composition/cpp20_coroutines.html","Asio coroutines")),
        "<p>Intel Core i9-14900K · WSL2 · Clang 23.1.7 · libc++ · Release · Boost 1.92 · cnetmod 822365ea</p>")

    def sharding(hot):
        uniform = 80000 - hot
        busiest = hot + uniform // 8
        return [f"{hot/800:.0f}%", f"{busiest:,}", f"{uniform//8:,}", f"{busiest/10000:.1f}×"]
    pages["vs/seastar"] = guide(t("cnetmod vs Seastar","cnetmod 与 Seastar 的多核调度"),
        t("Eight workers receive 10,000 requests each. One shard can still handle 66,000 updates. The difference is where the state lives.",
          "8 个线程各收到 1 万次请求，为什么其中一个分片却要处理 6.6 万次更新？关键在于连接由谁接收，数据又归谁管理。"),
        pair(t("Trace a counter update","跟踪一次计数器更新"),
             "Suppose worker 2 receives an update to key 42. A modulo-8 partition places it on shard 2. Key 43 belongs on shard 3, so the next update from the same connection crosses a worker boundary. Both frameworks can implement this policy. They expose different operations for doing so.",
             "假设连接分给了线程 2，计数器按键对 8 取模。更新键 42 时，数据就在分片 2。下一条消息更新键 43，数据却在分片 3。同一条连接的两次更新，只有第二次需要跨线程。两套框架都可以实现这条分片规则。"),
        grid([t("Operation","操作"),"cnetmod","Seastar"],[
            [t("Pick a worker","选择执行位置"),"worker_ios()[owner]","sharded<T>::invoke_on"],
            [t("Run locally","访问本地数据"),t("Worker-owned state","应用管理线程本地数据"),"sharded<T>::local()"],
            [t("Get a result","取得结果"),t("Explicit reply channel","显式传回结果"),"future<T>"]]),
        pair(t("Send work to the owner","如何把更新送到目标线程？"),
             "The fragments assume a running service and a counter on each shard. In Seastar, invoke_on selects the service instance and returns a future. In cnetmod, spawn_on schedules a task. If a client needs the updated count, provide a reply channel and handle cancellation.",
             "以下片段假设服务已启动，每个分片维护一份计数器。Seastar 的 invoke_on 选择目标服务实例并返回 future。cnetmod 的 spawn_on 负责投递任务。如果客户端还要读取更新后的值，应用需要安排返回通道和取消逻辑。"),
        sample("// Seastar · seastar::sharded<Counters> counters\nauto count = co_await counters.invoke_on(key % 8,\n    [key](Counters& local) { return local.increment(key); });"),
        sample("// cnetmod · increment(key) returns task<void>\n// Cache worker_ios() during startup.\nconst auto owner = key % workers.size();\ncnetmod::spawn_on(*workers.at(owner), increment(key));"),
        refs(link("https://github.com/scylladb/seastar/blob/master/include/seastar/core/sharded.hh","Seastar sharded.hh"),
             source("src/executor/pool.cppm","spawn_on"),source("src/executor/server_context_impl.cpp","worker_ios")),
        pair(t("How one key creates a queue","热点键如何拖慢整个服务？"),
             "This is a calculation, not a throughput measurement. Of 80,000 updates, send the hot fraction to one owner and spread the rest evenly across all eight shards. At 80%, that owner receives 64,000 + 16,000 / 8 = 66,000 updates. The last column compares the busiest shard with the average.",
             "下面是按请求数计算的模型，未测量框架吞吐量。共 8 万次更新，热点请求全部归一个分片，其余均分给 8 个分片。热点占 80% 时，最忙分片收到 64,000 + 16,000 ÷ 8 = 66,000 次更新。末列用它除以平均值 10,000。"),
        grid([t("Hot key","热点占比"),t("Busiest","最忙分片"),t("Each other","其余每片"),t("vs mean","相对均值")],[sharding(n) for n in (0,20000,40000,64000,80000)]),
        pair(t("Choose by consistency needs","按一致性要求选方案"),
             "For an exact balance, keep one owner per key and record the busiest shard’s queue time. Seastar exposes that ownership directly. For approximate analytics, count locally and merge periodically. A cnetmod service that already owns HTTP connections per worker can use that pattern without a cross-worker hop on every request.",
             "余额扣减需要按键串行处理时，可以优先评估 Seastar 的分片服务，盯住最忙分片的排队时间。若只是统计访问量，允许短暂延迟，就能让 cnetmod 各线程先在本地累加，再定时合并，省去每次请求都跨线程投递的成本。"))
    return pages
