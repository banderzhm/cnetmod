"""Simplified Chinese pages with links to runnable examples and benchmark logs."""


def translated(guide, section, source, link, sample, pr, result, table, build):
    board = f'在 {link(result, "2026 年 12 月 29 日的 HttpArena 测试结果")}中，cnetmod 在 PR #2117 默认复合榜的七个赛道均列第一。'
    table = (table.replace("Protocol family", "协议类别").replace("Score", "得分")
             .replace("Rank", "名次").replace("1 of ", "1 / "))
    demo = source("examples/http/http_demo.cpp", "HTTP 服务端和客户端示例")
    return {
        "": guide("面向服务器与网关的 C++23 网络框架",
            "用一套协程运行时开发 HTTP/3、WebSocket 和 gRPC 服务，支持 Linux、Windows 与 macOS。",
            "<h2>HttpArena 七个赛道均排第一</h2><p>" + board + "</p>", table,
            '<p><a href="benchmarks/">查看各项测试与原始日志</a></p>',
            section("从一个 HTTP 请求开始", f'按{source("docs/zh/getting-started.md","中文构建指南")}安装支持 C++23 模块的工具链，在 Linux 上编译解析器和路由测试。再对照{demo}，查看请求从读取到写回响应的完整流程。'), sample(build)),
        "benchmarks": guide("cnetmod 性能测试与 HttpArena 排名",
            "对照 HTTP、WebSocket、gRPC 等七项复合榜，按测试负载查看吞吐量、连接数和测试日志。",
            "<p>" + board + "</p>", table,
            section("这些分数能直接比较吗？","每个赛道的测试项目和参赛数量不同。HTTP/3 的 2,000 分和 HTTP/1.1 的 6,788.8 分只适合在各自赛道内比较。表格汇总了 64 核 AMD Ryzen Threadripper PRO 3995WX 上多轮测试的结果，公开榜单可能继续变化。"),
            section("怎样选择参考数据？",f'短请求可以参考 {link(result,"HTTP/1.1 基准测试")}，4,096 个连接下每秒处理 4,323,166 次请求。涉及异步等待的业务可参考 {link(pr+"8154277972","异步测试")}，32,000 个连接下每秒处理 2,910,396 次请求。'),
            section("怎样复测？","固定连接数、报文大小、TLS 配置、流水线深度和 CPU 分配。先让服务预热，多轮记录吞吐量、尾延迟、错误率、内存和 CPU 时间。")),
        "http3": guide("用 C++23 构建 HTTP/3 与 QUIC 服务",
            "了解 cnetmod 的 QUIC 编译选项、BoringSSL 依赖和 HTTP/3 静态文件性能。",
            section("启用 HTTP/3",f'同时打开 HTTP、QUIC 和 BoringSSL 的 QUIC 支持。证书配置和传输参数可查阅{source("skill/http/http3-quic.md","HTTP/3 开发指南")}。以下命令在仓库根目录执行。'),
            sample("cmake -S . -B build -G Ninja -DCMAKE_CXX_COMPILER=clang++ -DCNETMOD_ENABLE_HTTP=ON -DCNETMOD_ENABLE_QUIC=ON -DCNETMOD_ENABLE_BORINGSSL_QUIC=ON -DCNETMOD_USE_MIMALLOC=OFF -DCNETMOD_BUILD_TESTS=ON\ncmake --build build --target test_http3_frame\nctest --test-dir build -R '^test_http3_frame$' --output-on-failure"),
            section("静态文件吞吐量有多大？",f'{link(pr+"8143324206","64 个连接的测试")}中，基础请求每秒 9,317,646 次，静态文件每秒 1,059,173 次。评估文件服务时应重点看第二项，并结合实际文件大小复测。{source("src/protocol/http/v3/static_files.cpp","静态文件源码")}展示了响应头和内容的缓存方式。')),
        "websocket": guide("C++ WebSocket 服务与消息吞吐量",
            "为聊天、行情推送和批量消息选择合适的 WebSocket 测试方法。",
            section("为什么有两个吞吐量？",f'在{link(pr+"8148082215","同一轮 4,096 连接测试")}中，普通回显每秒处理 4,506,062 条消息，流水线回显每秒处理 68,523,913 条。流水线允许客户端连续发送请求。如果客户端每次都要等回复，请参考普通回显。'),
            section("慢客户端会怎样影响服务？",f'从{source("examples/websocket/multicore_ws.cpp","多线程示例")}开始，限制每个连接的发送队列。加入读取缓慢的客户端后，记录排队时间、积压字节数和丢弃消息数。'),
            section("从 HTTP 切换到 WebSocket",f'参照{source("examples/http/websocket_upgrade_demo.cpp","协议升级示例")}和{source("testing/tests/test_websocket_frame.cpp","帧解析测试")}，检查升级后首条消息是否完整。')),
        "million-connections": guide("百万 HTTP 长连接需要多少内存？",
            "用 HttpArena 的百万连接数据估算进程开销，并区分连接容量、请求速率与尾延迟。",
            section("百万连接的实测开销",f'{link(pr+"8152526781","connections-1m 原始日志")}记录了每秒 249,956 次请求，P99 为 69 微秒，P99.9 为 99 微秒。该次测试限制了请求速率，因此不能据此估算峰值吞吐量。'),
            section("每个连接约 4.48 KiB", "将进程占用的 4,378.9 MiB 除以一百万即可得到这个平均数。规划机器容量时，还需要为内核套接字、TLS、排队消息和业务会话留出空间。"),
            section("检查负载分布",f'先确认客户端和服务端的文件描述符上限，再比较各工作线程的利用率。{source("src/executor/server_context_impl.cpp","线程调度源码")}展示了连接分配和可选的 CPU 绑核逻辑。')),
        "ai-development": guide("用 AI 编程助手开发 C++23 服务",
            "给编程助手提供匹配当前版本的模块示例、接口约束和测试命令，减少无效的编译尝试。",
            section("从路由开始", f'先读{source("llms.txt","项目索引")}与{source("skill/http/http-server.md","HTTP 开发指南")}，再对照{demo}和{source("testing/tests/test_http_router.cpp","路由测试")}确认函数签名。'),
            section("可直接使用的任务描述","添加 GET /health，返回 200 和简短 JSON。沿用当前仓库的 handler 签名，补充正常访问、未知路径和错误方法的测试。列出运行的命令及测试结果。"),
            section("怎样验收？","在已配置 C++23 Modules 的 Linux 环境中运行以下回归测试。对新增端点还要实际发起请求，检查响应码和 JSON 内容。"),sample(build)),
    }
