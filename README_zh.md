# cnetmod — 支持 HTTP/3、WebSocket 和 gRPC 的 C++23 网络框架

[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)

cnetmod 是一个面向 HTTP 服务器、API 网关、实时通信与分布式后端的 C++23 网络框架与全栈异步协议库。在同一套 Shared-Nothing 协程运行时（`io_uring`、`IOCP`、`kqueue`、`epoll`）之上，原生统一了 **HTTP/1.1、HTTP/2、HTTP/3（QUIC）、WebSocket、gRPC**，以及 **PostgreSQL、MySQL、Redis、MongoDB、ClickHouse、Kafka、MQTT、AMQP、Raft** 等全栈异步协议。

在 [2026 年 12 月 29 日的 HttpArena 测试结果](https://github.com/http-arena/HttpArena/pull/2117#issuecomment-8169158692)中，cnetmod 在 [PR #2117](https://github.com/http-arena/HttpArena/pull/2117) 默认复合榜的七个赛道均排名第一。

[快速开始](#快速开始) · [性能基准测试](#性能基准测试) · [中文文档](docs/zh/README.md)

<p>
  <a href="https://github.com/banderzhm/cnetmod/actions/workflows/linux-clang.yml"><img src="https://img.shields.io/github/actions/workflow/status/banderzhm/cnetmod/linux-clang.yml?label=Linux" alt="Linux"></a>
  <a href="https://github.com/banderzhm/cnetmod/actions/workflows/macos-clang.yml"><img src="https://img.shields.io/github/actions/workflow/status/banderzhm/cnetmod/macos-clang.yml?label=macOS" alt="macOS"></a>
  <a href="https://github.com/banderzhm/cnetmod/actions/workflows/windows-msvc.yml"><img src="https://img.shields.io/github/actions/workflow/status/banderzhm/cnetmod/windows-msvc.yml?label=Windows" alt="Windows"></a>
  <a href="https://github.com/banderzhm/cnetmod/actions/workflows/develop.yml"><img src="https://img.shields.io/github/actions/workflow/status/banderzhm/cnetmod/develop.yml?branch=develop&label=Develop%20CI" alt="Develop CI"></a>
</p>

[English](README.md) | 简体中文 | [llms.txt](llms.txt) | [中文官网](https://banderzhm.github.io/cnetmod/zh/)

---

## 核心优势

- **原生 C++23 模块与协程**：从零基于 `import cnetmod.*;` 与 C++23 无栈协程设计，告别传统头文件宏泥潭与回调嵌套，提供清晰的结构化并发模型。
- **线程模型**　每个工作线程使用独立的事件循环。CPU 绑核默认关闭，可按需开启。
- **统一运行时，全栈协议内置**：一套依赖即可覆盖 Web 服务、API 网关、RPC 后端、物联网 Broker 与分布式服务，无需拼装多套互不兼容的网络库。
- **集成方式**　用 CMake 选择协议组件，按[开发指南](skill/SKILL.md)接入。

---

## 性能基准测试

### 1. HttpArena PR #2117 复合榜

下表汇总了 AMD Ryzen Threadripper PRO 3995WX（64 核）上的多轮测试。吞吐量对应各自的测试负载，排名以该次 PR 快照为准，公开榜单会随时间变化。

[HTTP/1.1](https://github.com/http-arena/HttpArena/pull/2117#issuecomment-8169158692) · [async](https://github.com/http-arena/HttpArena/pull/2117#issuecomment-8154277972) · [HTTP/3](https://github.com/http-arena/HttpArena/pull/2117#issuecomment-8143324206) · [WebSocket](https://github.com/http-arena/HttpArena/pull/2117#issuecomment-8148082215) · [gRPC](https://github.com/http-arena/HttpArena/pull/2117#issuecomment-8004152051) · [1M connections](https://github.com/http-arena/HttpArena/pull/2117#issuecomment-8152526781)

| 赛道 / 协议家族 | 排名 | 总分 | 官方实测亮点 |
|---|---:|---:|---|
| **HTTP/1.1** | **#1&nbsp;/&nbsp;55** | **6788.8** | `baseline-4096`: **432 万 req/s** · `async-32000`: **291 万 req/s** · `json-tls-4096`: **188 万 req/s** · `connections-1m`: **69 μs P99** |
| **HTTP/2** | **#1&nbsp;/&nbsp;23** | **2949.0** | `baseline-h2c` / `baseline-h2` / `static-h2` 全原生 HTTP/2 栈 |
| **HTTP/3&nbsp;(QUIC)** | **#1&nbsp;/&nbsp;12** | **2000.0** | `baseline-h3-64`: **932 万 req/s** · `static-h3-64`: **106 万 req/s** |
| **WebSocket** | **#1&nbsp;/&nbsp;24** | **3000.0** | `echo-ws-4096`: **451 万 msg/s** · `echo-ws-pipeline-4096`: **6,852 万 msg/s** |
| **gRPC** | **#1&nbsp;/&nbsp;8** | **2000.0** | `unary-grpc-tls-256`: **734.39 万 req/s** |
| **Gateway** | **#1&nbsp;/&nbsp;5** | **3000.0** | 反向代理与 API 网关综合场景 |
| **Database** | **#1&nbsp;/&nbsp;8** | **2000.0** | 原生异步数据库驱动综合场景 |

### 2. 本机双平台同等配置实测（Intel Core i9-14900K）

在 **Intel Core i9-14900K** 上使用相同服务端（`crosslang_cnetmod_server`）与相同压测客户端（`oha`，`256` 并发连接 / `16×16` H2 流，每项 3 轮均值，0 错误）对比 **Windows 原生（`IOCP` + VS 2026 MSVC 19.51）** 与 **WSL2 Linux（`io_uring` + Clang 23.1.7）**：

| 协议 / 场景 | **Windows 原生（`IOCP`，VS 2026）** | **WSL2 Linux（`io_uring`，Clang 23.1.7）** |
|---|---|---|
| **HTTP/2（`h2c`，`16×16` 流）** | **177 万 req/s**（P99 **0.23 ms**，16w） | **71.9 万 req/s**（8+8w）· **135 万 req/s**（16+16w） |
| **HTTPS/2（`16×16` 流）** | **140 万 req/s**（P99 **0.28 ms**，8w） | **64.4 万 req/s**（8+8w）· **111 万 req/s**（16+16w） |
| **HTTP/1.1（`256` 连接）** | **80.7 万（8w）/ 90.7 万 req/s（16w）**（P99 **0.70 ms**） | **150 万 req/s**（`oha` 16+16w）· **314 万 req/s**（C++ 压测 8+8w） |
| **HTTPS/1.1（`256` 连接）** | **55.5 万 req/s**（P99 **0.73 ms**，8w） | **119 万 req/s**（`oha` 16+16w） |
| **静态文件（`12KB`）/ Gzip JSON** | — *（Linux `io_uring` 专项）* | **136 万 req/s（16.98 GB/s）** · **40.2 万 req/s**（`libdeflate`） |
| **WebSocket 回显（`bench_ws`）** | **58.1 万均值 / 62.8 万峰值 msg/s**（`16/16`） | **7.01 万均值 / 7.28 万峰值 msg/s**（WSL2 `8/8`） |
| **MQTT QoS0 Broker（`bench_mqtt`，零丢包）** | **38.5 万均值 / 38.9 万峰值 msg/s** | **123 万均值 / 138 万峰值 msg/s** |
| **Raft 分布式共识（`bench_raft`）** | — *（Linux Release 专项）* | 单节点 **517 万 – 550 万 ops/s** · 5 节点 **80 万 – 83 万 ops/s** |

---

## 协议生态矩阵

| 领域 | 支持协议与版本 | 核心生产能力 |
|---|---|---|
| **Web 与 RPC** | `HTTP/1.1` · `HTTP/2` · `HTTP/3 (QUIC)` · `WebTransport` · `WebSocket` · `gRPC` | TLS 1.3（BoringSSL）、类型注入提取器、路由与中间件、静态文件服务、Gzip / Brotli |
| **数据库与 ORM** | `PostgreSQL` · `MySQL` · `Redis` · `MongoDB` · `ClickHouse` | 强类型实体 ORM、MyBatis 风格 XML Mapper、分库分表、XA 事务、RESP3 与集群 |
| **消息与流处理** | `Kafka` · `MQTT v3.1.1 / v5.0` · `AMQP 0-9-1` · `AMQP 1.0` | Broker 与客户端、消费者组、事务消息、兼容 RabbitMQ 与 ActiveMQ Artemis |
| **分布式共识** | `Raft` | 选主、日志复制、快照压缩、成员变更（Joint Consensus）、TLS / mTLS 传输 |
| **物联网、代理与 AI** | `Modbus (TCP/UDP/RTU)` · `CoAP / CoAPS` · `SOCKS5` · `OpenAI` · `串口` | RFC 7252 Observe/分块传输、DTLS、代理鉴权（GSSAPI）、异步流式对话 |

---

## 平台与工具链支持

CI 覆盖 Linux、Windows 和 macOS。每次运行的测试范围取决于触发方式。

| 平台 | 原生异步 I/O 引擎 | 工具链 | 支持状态 |
|---|---|---|---|
| **Linux** | `io_uring` / `epoll` | Clang 22 / 23 + `libc++` | 支持 |
| **Windows** | `IOCP`（可选 `RIO`） | Visual Studio 2026 (MSVC) | 支持 |
| **macOS** | `kqueue` | Clang 21 + `libc++` | 支持 |

---

## 快速预览

### 编译期类型注入 Handler：HTTP + Redis + MySQL XML + 异步后台任务

零样板代码、零运行时反射——路径参数、查询参数、服务依赖注入与带异常隔离的后台协程调度器，全部由 C++23 编译器从 Handler 形参签名自动提取：

```cpp
import std;
import cnetmod.coro;
import cnetmod.protocol.http.extractors;

namespace cn = cnetmod;
using namespace cnetmod::http;

// POST /posts/:id/like —— 先秒回 202，重活交由后台协程异步处理
app.post("/posts/:id/like", [](
    path<std::int64_t>     id,
    state<post_repository> posts,
    state<redis_board>     board,
    background             bg
) -> cn::task<json_response> {
    co_await posts->increment_like(*id);                         // MySQL XML Mapper 持久化
    auto score = co_await board->zincrby("leaderboard", 1, *id); // Redis ZSET 实时加分

    bg.dispatch([posts, post_id = *id]() -> cn::task<void> {     // 后台异步发事件，异常自动隔离
        co_await posts->publish_like_event(post_id);
    });

    co_return json_response::accepted(
        std::format(R"({{"post_id":{},"likes":{}}})", *id, score));
});

// GET /leaderboard?top=10 —— 可选查询参数 + Redis Top-N + MySQL XML 批量回表
app.get("/leaderboard", [](
    query<std::optional<int>, "top"> top,
    state<post_repository>           posts,
    state<redis_board>               board
) -> cn::task<json_response> {
    auto ids  = co_await board->top_ids("leaderboard", top->value_or(10));
    auto rows = co_await posts->find_by_ids(ids);                // XML <foreach> 批量回表
    co_return json_response::ok(serialize_leaderboard(rows));
});
```

### 强类型实体 ORM、动态 XML 与声明式分库分表

同一套异步运行时原生内置编译期类型校验实体 ORM、MyBatis 风格 XML Mapper，以及通过 `application.yml` 声明、业务零侵入的分库分表：

```cpp
struct post_record {
    std::int64_t id{}, tenant_id{}, likes{}, version{};
    std::string  title;
    std::optional<cnetmod::orm::calendar_datetime> deleted_at;
};

CNETMOD_MODEL(post_record, "posts",
    CNETMOD_FIELD(id,         "id",         bigint,   PK | AUTO_INC),
    CNETMOD_FIELD(tenant_id,  "tenant_id",  bigint,   TENANT_ID),
    CNETMOD_FIELD(title,      "title",      varchar),
    CNETMOD_FIELD(likes,      "likes",      bigint),
    CNETMOD_FIELD(version,    "version",    bigint,   VERSION),
    CNETMOD_FIELD(deleted_at, "deleted_at", datetime, NULLABLE | LOGIC_DELETE))

// 成员指针编译期类型检查 + 异步分页
cnetmod::orm::query_wrapper<post_record> q;
q.ge(&post_record::likes, std::int64_t{100}).order_by_desc(&post_record::likes);
auto page = co_await posts->page(q, /*page_no=*/1, /*page_size=*/20);
```

```xml
<!-- mapper/PostMapper.xml -->
<mapper namespace="PostMapper">
  <update id="incrementLike">
    UPDATE posts SET likes = likes + 1 WHERE id = #{post_id}
  </update>
  <select id="findByIds">
    SELECT id, title, likes FROM posts WHERE id IN
    <foreach collection="ids" item="id" open="(" close=")" separator=",">#{id}</foreach>
  </select>
</mapper>
```

```yaml
# application.yml —— 业务代码零侵入的透明分库分表
orm:
  sharding:
    enabled: true
    topologies:
      orders:
        logical_table: orders
        table_count: 64
        databases: [orders-0, orders-1]
        scatter_gather: false
        distributed_transactions: true
```

---

## 可复现基准明细与证据

<details>
<summary><strong>展开查看：跨语言 HTTP/1–3 完整对比（i9-14900K，cnetmod vs Rust / Go / Java）</strong></summary>

<br>

Arch Linux / WSL2，服务器与 `oha 1.15.0` 客户端分别绑定互不重叠的 16 个 CPU（Clang 22.1.8、`io_uring`、`mimalloc`，每项 3 轮均值）。原始 JSON 与完整分位数据保存在 [`testing/bench/results/crosslang/2026-08-05-arch-go-java26`](testing/bench/results/crosslang/2026-08-05-arch-go-java26)。

![HTTP 跨语言吞吐性能柱状图](docs/assets/crosslang-http-throughput-arch-2026-08-05.png)

| 协议 | **cnetmod** | Rust 对照 | Go | Java 26 (Jetty) |
|---|---:|---:|---:|---:|
| **HTTP/1.1** | **1.501M req/s** (P99 0.68ms) | 1.059M (`Hyper`) / 1.485M (`tokio-uring`) | 1.112M (`fasthttp`) / 510K (`net/http`) | 678K |
| **HTTPS/1.1** | **1.192M req/s** (P99 0.80ms) | 889K (`Hyper`) | 1.021M (`fasthttp`) / 587K (`net/http`) | 455K |
| **HTTP/2 (`h2c`)** | **1.354M req/s** (P99 0.39ms) | 1.142M (`monoio-h2`) / 104K (`Hyper`) | 240K (`net/http`) | 558K |
| **HTTPS/2** | **1.106M req/s** (P99 0.40ms) | 95K (`Hyper`) | 247K (`net/http`) | 379K |
| **HTTP/3 (QUIC)** | **259K req/s** (P99 1.59ms) | 185K (`Quinn/h3`) | 332 req/s (`quic-go`) | 请求超时 |

</details>

<details>
<summary><strong>展开查看：Windows IOCP 详细数据与文档导航</strong></summary>

<br>

| 测试项（Windows VS 2026 MSVC 19.51 / IOCP） | 配置 | 吞吐 |
|---|---|---:|
| HTTP/2 `h2c`（`crosslang_cnetmod_server` + `oha`） | 8w / 16w，`16×16` 流，3 轮均值 | **176 万 / 177 万 req/s**（P99 **0.23 ms**） |
| HTTPS/2（`crosslang_cnetmod_server` + `oha`） | 8w，`16×16` 流，3 轮均值 | **140 万 req/s**（P99 **0.28 ms**） |
| HTTP/1.1（`crosslang_cnetmod_server` + `oha`） | 8w / 16w，`256` 连接，3 轮均值 | **80.7 万 / 90.7 万 req/s**（P99 **0.70 ms**） |
| HTTPS/1.1（`crosslang_cnetmod_server` + `oha`） | 8w，`256` 连接，3 轮均值 | **55.5 万 req/s**（P99 **0.73 ms**） |
| WebSocket 回显（`bench_ws.exe 1000 16`） | 16w，3 轮均值 / 峰值 | **580.85K 均值 / 627.74K 峰值 msg/s** |
| MQTT QoS0 Broker 突发（`bench_mqtt.exe 20000 8`） | 4w Broker / 8 pub，零丢包 | **385.37K 均值 / 388.63K 峰值 msg/s** |
| gRPC / HTTP/3（历史完整矩阵） | [`windows-http-grpc-2026-08-05.md`](testing/bench/results/windows-http-grpc-2026-08-05.md) | **220.8K / 77.6K req/s** |

- Raft 指南：[docs/zh/protocols/raft.md](docs/zh/protocols/raft.md)
- 第三方依赖集成指南：[docs/zh/advanced/thirdparty-dependency-integration.md](docs/zh/advanced/thirdparty-dependency-integration.md)
- AI 编程助手 Skill 索引：[skill/SKILL.md](skill/SKILL.md) · [llms.txt](llms.txt)

</details>

---

## 快速开始

### 构建要求

**CMake 4.0+** 是 C++23 模块支持所必需的。

**Windows**: 最新 Visual Studio 2026，并启用 C++23 模块。

**Linux**: Clang 22 / 23 + `libc++` + `liburing-dev`。
```bash
wget https://apt.llvm.org/llvm.sh && chmod +x llvm.sh
sudo ./llvm.sh 22 all
sudo apt install libc++-22-dev libc++abi-22-dev liburing-dev
```

**macOS**: Homebrew LLVM 21+（系统 clang 不支持 C++23 模块）。
```bash
brew install llvm ninja cmake
export PATH="/opt/homebrew/opt/llvm/bin:$PATH"  # Apple Silicon
export PATH="/usr/local/opt/llvm/bin:$PATH"      # Intel Mac
```

### 克隆与构建

协议与辅助目标均支持按需开启，仅编译业务实际使用的组件即可：

```bash
git clone --recursive https://github.com/banderzhm/cnetmod.git
cd cnetmod

# 精简 SDK 核心构建
cmake -B build -DCNETMOD_DEPENDENCY_MODE=system
cmake --build build --target cnetmod_core

# 完整验证构建（全协议 + 单测 + 示例）
cmake -B build-full -DCNETMOD_DEPENDENCY_MODE=system \
  -DCNETMOD_ENABLE_ALL_PROTOCOLS=ON \
  -DCNETMOD_BUILD_TESTS=ON -DCNETMOD_BUILD_EXAMPLES=ON
cmake --build build-full --target cnetmod_build_all
```

<details>
<summary><strong>展开查看：预编译 SDK、vcpkg 与 Conan 2 构建方式</strong></summary>

<br>

- **预编译 SDK**　从 [GitHub Releases](https://github.com/banderzhm/cnetmod/releases) 选择与编译器、标准库和目标平台匹配的压缩包。按[分发指南](skill/infra/distribution.md)核对 ABI 清单。
- **vcpkg manifest（`vcpkg.json`）**：
  ```bash
  cmake -B build-vcpkg \
    -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" \
    -DCNETMOD_DEPENDENCY_MODE=vcpkg -DCNETMOD_BUILD_EXAMPLES=ON
  cmake --build build-vcpkg --target cnetmod_build_all
  ```
  Windows + Visual Studio 2026 请附加 `-G"Visual Studio 18 2026" -DVCPKG_TARGET_TRIPLET=x64-windows-vs2026 -DVCPKG_OVERLAY_TRIPLETS=cmake/vcpkg-triplets`。
- **Conan 2**：
  ```bash
  conan install . --output-folder=build-conan --build=missing -s build_type=Release -s compiler.cppstd=23
  cmake --preset conan-default
  cmake --build --preset conan-release --target cnetmod_core
  ```
- **手动指定 `libc++` 模块路径**（仅当 Linux/macOS 自动检测失败时使用）：
  ```bash
  cmake -B build \
    -DLIBCXX_MODULE_DIRS=/usr/lib/llvm-22/share/libc++/v1 \
    -DLIBCXX_INCLUDE_DIRS=/usr/lib/llvm-22/include/c++/v1
  ```

</details>

---

## 架构与模块全景

纯 C++23 模块接口（`.cppm`），由 CMake 按目标平台自动选择原生异步 I/O 实现；无传统头文件宏污染，无第三方执行器类型泄漏到公开模块边界：

| 分层 | 模块列表 |
|---|---|
| **运行时与协程** | `cnetmod.core` · `cnetmod.coro` · `cnetmod.io` · `cnetmod.executor` · `cnetmod.utils` |
| **应用框架与 ORM** | `cnetmod.application`（YAML 配置、DI、OpenTelemetry、`task_supervisor`）· `cnetmod.orm`（实体 ORM、XML Mapper、分库分表） |
| **Web 与 RPC** | `cnetmod.protocol.http` · `cnetmod.protocol.http.extractors` · `cnetmod.protocol.http.static_files` · `cnetmod.protocol.http.middleware.*` · `cnetmod.protocol.quic` · `cnetmod.protocol.websocket` · `cnetmod.protocol.grpc` |
| **数据库** | `cnetmod.protocol.postgresql` · `cnetmod.protocol.mysql` · `cnetmod.protocol.redis` · `cnetmod.protocol.mongodb` · `cnetmod.protocol.clickhouse` |
| **消息与分布式** | `cnetmod.protocol.kafka` · `cnetmod.protocol.mqtt` · `cnetmod.protocol.amqp091` · `cnetmod.protocol.amqp10` · `cnetmod.protocol.raft` |
| **传输、物联网与 AI** | `cnetmod.protocol.tcp` · `cnetmod.protocol.udp` · `cnetmod.protocol.modbus` · `cnetmod.protocol.coap` · `cnetmod.protocol.socks5` · `cnetmod.protocol.openai` |

---

## 与常见 C++ 网络框架的架构对比

面向技术选型的客观能力维度对照：

| 对比维度 | **cnetmod** | Boost.Asio / Beast | Drogon | Seastar | uWebSockets |
|---|---|---|---|---|---|
| **C++ 标准与模块化** | 纯 **C++23 Modules**（`.cppm`）+ 原生协程 | 头文件为主（C++11–20） | 头文件为主（C++17/20） | C++20/23 Future/协程 | 头文件为主（C++17/20） |
| **原生异步 I/O 后端** | `io_uring`、`IOCP`（`RIO`）、`kqueue`、`epoll` | `epoll`、`IOCP`、`kqueue`、`io_uring` | `epoll`、`kqueue`、`IOCP` | Linux 为主（`io_uring` / DPDK / `aio`） | `epoll`、`kqueue`、`libuv`（可选 `io_uring`） |
| **跨平台 CI 验证** | Linux + Windows + macOS（Debug & Release） | 跨平台 | 跨平台 | 以 Linux 为主 | 跨平台 |
| **Web 与 RPC 协议** | **HTTP/1.1、HTTP/2、HTTP/3 (QUIC)、WebSocket、gRPC** | HTTP/1.1、WebSocket（via Beast） | HTTP/1.1、WebSocket | HTTP/1.1 | HTTP/1.1、HTTP/3（可选）、WebSocket |
| **内置数据与分布式生态** | PostgreSQL、MySQL、Redis、MongoDB、ClickHouse、ORM/XML、分库分表、Kafka、MQTT、AMQP、**Raft** | 仅传输层 | PostgreSQL、MySQL、SQLite、Redis、ORM | 偏向定制存储/RPC 引擎 | 聚焦 HTTP / WebSocket |

---

## 选型与实践指南

[Boost.Asio](https://banderzhm.github.io/cnetmod/zh/vs/boost-asio/) · [Boost.Beast](https://banderzhm.github.io/cnetmod/zh/vs/boost-beast/) · [Drogon](https://banderzhm.github.io/cnetmod/zh/vs/drogon/) · [Seastar](https://banderzhm.github.io/cnetmod/zh/vs/seastar/) · [HTTP/2](https://banderzhm.github.io/cnetmod/zh/http2/) · [HTTP/3](https://banderzhm.github.io/cnetmod/zh/http3/) · [API Gateway](https://banderzhm.github.io/cnetmod/zh/api-gateway/) · [PostgreSQL](https://banderzhm.github.io/cnetmod/zh/postgresql/) · [WebSocket](https://banderzhm.github.io/cnetmod/zh/websocket/) · [gRPC](https://banderzhm.github.io/cnetmod/zh/grpc/) · [MQTT](https://banderzhm.github.io/cnetmod/zh/mqtt/) · [Redis](https://banderzhm.github.io/cnetmod/zh/redis/) · [百万连接](https://banderzhm.github.io/cnetmod/zh/million-connections/) · [AI 编程](https://banderzhm.github.io/cnetmod/zh/ai-development/)

## 常见问题（FAQ）

### `cnetmod` 能替代 Boost.Asio 或 Boost.Beast 吗？

**完全可以，而且远远不止于替代。** Boost.Asio / Beast 背负了近二十年 C++03/11 头文件模板、宏与完成令牌（completion token）的历史包袱，且仅覆盖传输层、HTTP/1.1 与 WebSocket；而 `cnetmod` **没有历史包袱**，从零基于纯 C++23 Modules、原生无栈协程与 `std::expected` 打造，在同一套 `io_uring` / `IOCP` / `kqueue` / `epoll` 运行时上直接提供**开箱即用的全栈异步协议**——覆盖 HTTP/1.1、HTTP/2、HTTP/3（QUIC）、WebSocket、gRPC，以及 PostgreSQL、MySQL、Redis、MongoDB、ClickHouse、Kafka、MQTT、AMQP 和 Raft（并在 HttpArena PR #2117 七大赛道全部登顶），彻底告别拼装多套互不兼容网络库的痛点。新建 C++23 服务可直接作为主力底座，存量 Asio 项目也可按服务边界平滑迁移（参考 [服务端示例](examples/http/http_demo.cpp)）。

### `cnetmod` 最适合哪些业务场景？

适合需要极致吞吐与低尾延迟的生产级 C++23 后端服务，包括 **AI 网关与大模型推理基础设施**（内置 AI/LLM 通信协议、低延迟 SSE 流式转发、**KV-Cache 感知路由与前缀缓存分发**）、高吞吐 API 网关与反向代理、实时 WebSocket / gRPC 服务、物联网 Broker（MQTT / Modbus / CoAP）以及分布式共识系统（Raft），用一套零历史包袱的统一运行时和全栈协议替代多套拼装网络库。

### `cnetmod` 只支持 Linux `io_uring` 吗？Windows 和 macOS 表现如何？

Linux 使用 `io_uring` 或 `epoll`，Windows 使用 `IOCP`（`RIO`），macOS 使用 `kqueue`，三端均通过持续 CI 验证。对比性能时请在目标部署平台使用相同负载实测。

### 如果只用 HTTP 或 gRPC，需要编译全部协议吗？

不需要。所有协议与扩展目标在 CMake 中均为按需开启，同时支持下载预编译 SDK 后通过 `find_package(cnetmod CONFIG REQUIRED COMPONENTS ...)` 按组件引入。

### AI 编程助手（Cursor、Claude Code、Codex、Antigravity 等）如何高效使用 `cnetmod`？

可直接将仓库根目录的 [`llms.txt`](llms.txt) 与 [`skill/SKILL.md`](skill/SKILL.md) 提供给 AI 助手，内含完整的模块导入规范、协程并发约束、HTTP 类型提取器与 ORM/分库分表最佳实践。

---

## 文档与生态

- **核心文档**：[快速入门](docs/zh/getting-started.md) · [系统架构](docs/zh/architecture.md) · [HTTP 与类型提取器](docs/zh/protocols/http.md) · [ORM 与分库分表](docs/zh/advanced/orm-guide.md) · [Raft 指南](docs/zh/protocols/raft.md)
- **AI 编码助手**：[`skill/SKILL.md`](skill/SKILL.md) · [`llms.txt`](llms.txt) · [`CITATION.cff`](CITATION.cff)
- **项目脚手架**：[cnetBoot](https://github.com/banderzhm/cnetBoot)

## 许可证

MIT 许可证。详见 [LICENSE](LICENSE)。
