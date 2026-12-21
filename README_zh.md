# cnetmod

[![License: MITNC-1.0](https://img.shields.io/badge/License-MITNC--1.0-red.svg)](https://github.com/the-shop/mitnc/blob/main/LICENSE)

面向生产场景的 C++23 异步网络基础设施，基于原生协程与平台原生 I/O 后端构建。

> 在 AI 编程时代，架构的成熟度已抹平开发难度的差异，性能与效率才是唯一的决胜标尺。

[![Linux Build](https://github.com/banderzhm/cnetmod/actions/workflows/linux-clang.yml/badge.svg)](https://github.com/banderzhm/cnetmod/actions/workflows/linux-clang.yml)
[![macOS Build](https://github.com/banderzhm/cnetmod/actions/workflows/macos-clang.yml/badge.svg)](https://github.com/banderzhm/cnetmod/actions/workflows/macos-clang.yml)
[![Windows Build](https://github.com/banderzhm/cnetmod/actions/workflows/windows-msvc.yml/badge.svg)](https://github.com/banderzhm/cnetmod/actions/workflows/windows-msvc.yml)

[English](README.md) | 简体中文

## 平台支持

| 平台 | I/O 引擎 | 编译器 | 状态 |
|----------|-----------|----------|--------|
| Windows | IOCP | 最新 Visual Studio 2026 (MSVC) | ✅ |
| Linux | io_uring + epoll | clang-21 + libc++ | ✅ |
| macOS | kqueue | clang-21 + libc++ | ✅ |

### AI 开发技能

[`skill/`](skill/) 目录包含 AI 辅助开发所需的项目专属指导。AI 代理应先阅读 [`skill/SKILL.md`](skill/SKILL.md)，再根据需要查阅 `skill/core`、`skill/coro`、`skill/database`、`skill/http`、`skill/infra`、`skill/protocols` 和 `skill/security` 下的专题说明。

### 工程化证据

- **架构**：采用 C++23 模块接口，通过 CMake 选择平台特定实现；IOCP、io_uring、epoll 和 kqueue 后端共享协程接口。
- **验证**：GitHub Actions 覆盖 Linux、macOS 和 Windows 构建配置；仓库包含单元测试、协议互操作测试、基准测试、混沌测试及重启恢复测试路径。
- **可复现性**：性能章节明确记录硬件、编译器、后端、负载和并发参数，并提供本地基准测试目标供验证。
- **运行特性**：协议客户端和 broker 在适用场景中提供重连、重试、流控、持久化、TLS/mTLS 和恢复机制；异步 API 使用结构化结果和错误码。

## 功能特性

### 核心运行时
- **协程引擎**: `task<T>`、`spawn()` 即发即弃、对称传输实现尾调用优化
- **I/O 上下文**: 平台原生事件循环（IOCP / io_uring / epoll / kqueue）+ 线程安全的 `post()`
- **多核支持**: `server_context` 包含专用接受线程 + N 个工作 `io_context` 线程 + stdexec 线程池
- **stdexec 集成**: `schedule()` sender、`async_scope`、`blocking_invoke()` 用于卸载阻塞调用

### 网络功能
- **TCP**: 异步 accept / connect / read / write，带 RAII socket 封装
- **UDP**: 异步 sendto / recvfrom
- **TLS/SSL**: 基于 OpenSSL 的 `ssl_context` / `ssl_stream`，支持异步握手、SNI、客户端证书
- **异步 DNS**: `async_resolve()` — 通过 stdexec 线程池 + `getaddrinfo` 实现非阻塞 DNS
- **串口**: 跨平台异步串口 I/O

### 协议支持
- **HTTP/1.1 & HTTP/2**: 完整服务器，包含路由器、中间件管道、分块传输、多部分上传；HTTP/2 通过 TLS + ALPN 协商，支持多路复用流
- **HTTP/3 / QUIC**: 完整客户端与服务器，支持 TLS 1.3、ALPN、QPACK 动态表、多路复用流、连接迁移、多路径与路径 MTU 探测
- **WebSocket**: 服务端从 HTTP 升级、帧编解码、ping/pong、per-message deflate
- **SOCKS5**: 代理协议客户端和服务端 — CONNECT、BIND、UDP ASSOCIATE 命令；认证方法（无认证、用户名/密码、RFC 1961 GSSAPI provider 回调）；支持 IPv4、IPv6 和域名
- **MQTT v3.1.1 / v5.0**: 完整 broker + 异步客户端 — QoS 0/1/2、保留消息、遗嘱、会话恢复、共享订阅、主题别名、自动重连；同步客户端封装
- **Kafka**: 异步生产者与消费组 — 元数据发现、API 版本协商、record batch、gzip/LZ4 压缩、幂等与事务生产、cooperative-sticky rebalance、手动提交 offset、SASL/TLS、重试与重连
- **AMQP 0-9-1**: RabbitMQ 兼容异步客户端 — channel、持久化 exchange/queue/binding、publisher confirm、QoS/prefetch、ACK/NACK、事务、心跳、自动重连与拓扑恢复、SASL/TLS
- **AMQP 1.0**: Artemis 兼容异步客户端 — SASL/TLS 连接、session、sender/receiver link、credit 流控、unsettled delivery outcome、显式 settlement、事务、重连与 link 恢复
- **MySQL**: 异步客户端，支持预处理语句、连接池、管道、事务管理、ORM（CRUD / 迁移 / 查询构建器 / MyBatis-Plus 风格 XML 映射器 / BaseMapper / 分页 / 软删除 / 乐观锁 / 多租户 / 缓存）
- **PostgreSQL**：异步 TLS 客户端，支持 SCRAM-SHA-256/MD5、预处理查询、请求取消，并可无缝复用现有 MySQL ORM 的模型、查询和会话 API
- **MongoDB**：异步 BSON/OP_MSG 客户端，支持 TLS、SCRAM-SHA-256、能力协商、严格协议边界与请求关联校验
- **Redis**: 异步客户端，支持 RESP 协议、连接池
- **Raft**: 复制状态机工具集，支持 leader 选举、日志复制、ReadIndex、leader lease / check-quorum、joint consensus 成员变更、snapshot install / compaction、LevelDB 持久化、TCP transport、TLS / mTLS 认证、传输指标、chaos / 重启恢复测试，以及分布式存储示例
- **Modbus**: 完整协议实现 — TCP/UDP/RTU（串口）客户端和服务端、所有标准功能码、连接池、CRC-16 校验、帧时序控制、数据存储（基于互斥锁和无锁通道）
- **CoAP**: 面向受限设备的 CoAP 协议栈 — RFC 7252 消息/选项编解码、confirmable 请求重传、Observe 订阅/通知、token/message-id 匹配、资源路由、Block1/Block2 辅助函数、CoAPS/DTLS context 支持
- **OpenAI**: 异步 API 客户端（聊天补全等）

### Raft 性能
Intel Core i9-14900K 上的 Release benchmark 结果：

| 场景 | 吞吐 |
|----------|------------|
| 单节点 append + commit | ~5.17M - 5.50M ops/s |
| 5 节点多数派复制 | ~0.80M - 0.83M ops/s |

可通过 `testing/bench/bench_raft.cpp` 在本地复测。实际结果会受编译器、allocator、存储后端、CPU 频率策略、网络 / loopback 环境影响。

完整说明见：[Raft](docs/zh/protocols/raft.md)。宿主项目存在相同第三方库时的接入方式见：[第三方依赖集成](docs/zh/advanced/thirdparty-dependency-integration.md)。

### HTTP 1–3 跨语言性能对比

[`testing/bench/crosslang`](testing/bench/crosslang) 提供可复现的统一执行器：除 cnetmod 和 Rust 外，还覆盖 Go 1.26（`net/http`、`fasthttp`、`quic-go`）与 Java 26（JDK 虚拟线程、Jetty）。已在 Arch Linux/WSL2（Go 1.26.5、OpenJDK 26.0.2）完成构建和冒烟验证：Go 的 HTTP/1.1、h2c、HTTPS/2、HTTP/3 均通过；Java 虚拟线程的 HTTP/1.1/TLS 及 Jetty 的 HTTP/1.1、h2c、HTTPS/2 均通过。Jetty 12.1.11 的 HTTP/3 虽可启动，但本机 curl HTTP/3 请求超时，因此默认不纳入正式计量，也没有发布其吞吐结论。运行命令、环境记录及该实验路径的诊断方式见执行器 README。

下图是可直接横向比较的完整实测：cnetmod、Rust、Statico、Go 与 Java 使用同一组服务器 16 CPU / 客户端 16 CPU、`oha 1.15.0`、每场景 3 轮以及统一的 `/hello` 响应。红色行代表成功率不完整，不能作为吞吐排名；其中 JDK 虚拟线程在 HTTP/1.1 仅 99.34%，HTTPS/1.1 仅 90.29%。Jetty HTTP/3 可以启动但请求超时，因此没有作为有效 HTTP/3 测量行列出。

![HTTP 跨语言吞吐性能柱状图](docs/assets/crosslang-http-throughput-arch-2026-08-05.png)

原始 JSON、机器环境与生成的 CSV/Markdown 汇总保存在 `testing/bench/results/crosslang/2026-08-05-arch-go-java26`。

测试环境为 Arch Linux / WSL2、Intel Core i9-14900K、Linux 6.18、Clang
22.1.8、Release、io_uring、mimalloc 和本机 loopback。服务端与 Rust
`oha` 客户端分别固定在两组互不重叠的 16 个 CPU 上。cnetmod 开启
`IORING_SETUP_COOP_TASKRUN`；固定 worker 亲和性在该环境中会降低吞吐，
因此保持关闭。HTTP/1.1 每轮 100 万请求，HTTP/2 每轮 25 万请求，HTTP/3
每轮 1 万请求。表中均为 3 轮平均值，包含本批次实际测量的全部实现/协议
端点；不可用端点会明确标注。

下表按协议分组显示。延迟列只保留最常用的 `P50 / P99`（毫秒）；完整
`P0/P50/P95/P99/P100` 已保留在链接的原始 JSON 和 CSV 中，避免 README 过宽。

#### HTTP/1.1

| 实现 | 吞吐 | P50 / P99 ms | 成功率 | 相对 Rust | 结论 |
|---|---:|---:|---:|---:|---|
| **cnetmod** | **1.501M req/s** | 0.132 / 0.682 | 100.00% | **+41.7%** | 通过 |
| Statico/tokio-uring | 1.485M req/s | 0.138 / 0.551 | 100.00% | +40.2% | 通过 |
| Statico/monoio | 1.439M req/s | 0.144 / 0.489 | 100.00% | +35.8% | 通过 |
| Go fasthttp | 1.112M req/s | 0.167 / 0.853 | 100.00% | +4.9% | 通过 |
| Rust Hyper | 1.059M req/s | 0.215 / 0.561 | 100.00% | 基线 | 通过 |
| Java 26 / Jetty | 678K req/s | 0.157 / 1.489 | 100.00% | -36.0% | 通过 |
| Go net/http | 510K req/s | 0.117 / 5.277 | 100.00% | -51.8% | 通过 |
| Java 26 / JDK 虚拟线程 | 482K req/s | 0.464 / 2.020 | **99.34%** | — | **部分失败，不参与排名** |

#### HTTPS/1.1

| 实现 | 吞吐 | P50 / P99 ms | 成功率 | 相对 Rust | 结论 |
|---|---:|---:|---:|---:|---|
| **cnetmod** | **1.192M req/s** | 0.165 / 0.804 | 100.00% | **+34.0%** | 通过 |
| Go fasthttp | 1.021M req/s | 0.185 / 0.838 | 100.00% | +14.8% | 通过 |
| Rust Hyper | 889K req/s | 0.246 / 0.640 | 100.00% | 基线 | 通过 |
| Go net/http | 587K req/s | 0.161 / 3.529 | 100.00% | -33.9% | 通过 |
| Java 26 / Jetty | 455K req/s | 0.247 / 2.791 | 100.00% | -48.9% | 通过 |
| Java 26 / JDK 虚拟线程 | 56K req/s | 0.364 / 51.770 | **90.29%** | — | **部分失败，不参与排名** |

#### HTTP/2 h2c

| 实现 | 吞吐 | P50 / P99 ms | 成功率 | 相对 Rust | 结论 |
|---|---:|---:|---:|---:|---|
| **cnetmod** | **1.354M req/s** | 0.180 / 0.393 | 100.00% | **+18.6%** | 通过 |
| Rust monoio-h2 | 1.142M req/s | 0.209 / 0.400 | 100.00% | 基线 | 通过 |
| Java 26 / Jetty | 558K req/s | 0.318 / 2.889 | 100.00% | -51.2% | 通过 |
| Go net/http | 240K req/s | 0.767 / 4.181 | 100.00% | -79.0% | 通过 |
| Rust Hyper | 104K req/s | 0.163 / 44.086 | 100.00% | -90.9% | 通过 |

#### HTTPS/2

| 实现 | 吞吐 | P50 / P99 ms | 成功率 | 相对 Rust | 结论 |
|---|---:|---:|---:|---:|---|
| **cnetmod** | **1.106M req/s** | 0.194 / 0.404 | 100.00% | **+1067.5%** | 通过 |
| Java 26 / Jetty | 379K req/s | 0.455 / 4.097 | 100.00% | +299.8% | 通过 |
| Go net/http | 247K req/s | 0.740 / 3.961 | 100.00% | +160.3% | 通过 |
| Rust Hyper | 95K req/s | 0.172 / 44.782 | 100.00% | 基线 | 通过 |

#### HTTP/3

| 实现 | 吞吐 | P50 / P99 ms | 成功率 | 相对 Rust | 结论 |
|---|---:|---:|---:|---:|---|
| **cnetmod** | **259K req/s** | 0.359 / 1.589 | 100.00% | **+39.7%** | 通过 |
| Rust Quinn/h3 | 185K req/s | 0.601 / 4.012 | 100.00% | 基线 | 通过 |
| Go quic-go | 332 req/s | 0.905 / 4.147 | 100.00% | -99.8% | 通过 |
| Java 26 / Jetty | 不可用 | — | 0.00% | — | **请求超时** |

HTTP/1.1 对比中，两端使用相同的 13 字节响应体，并且都只返回
`Content-Length`。cnetmod 默认的 `Server`、`Date` 和 `Content-Type`
行为没有改变；基准通过 `response_header_options` 显式关闭服务端自动响应头，
以匹配 Statico 的响应语义。原始 JSON、延迟分位数、成功率、工具版本、内核、
CPU 分配及运行开关保存在
[`testing/bench/results/crosslang/2026-08-05-arch-go-java26`](testing/bench/results/crosslang/2026-08-05-arch-go-java26)。

### HTTP / gRPC 性能
Windows Release benchmark，硬件为 Intel Core i9-14900K，Visual Studio 2026，IOCP，本机 loopback，多核模式（`mc:16/16`）：

| Benchmark | 命令 | 吞吐 |
|----------|---------|------------|
| HTTP/1.1 cleartext | `bench_http.exe 1000 16 multicore` | **338.66K req/s** |
| HTTP/2 h2c | `bench_http.exe 1000 16 multicore` | **255.04K req/s** |
| HTTPS/1.1 | `bench_http.exe 1000 16 multicore` | **306.28K req/s** |
| HTTPS/2 | `bench_http.exe 1000 16 multicore` | **235.49K req/s** |
| WebSocket echo | `bench_ws.exe 1000 16` | **456.59K msg/s** |
| WebSocket Secure echo | `bench_ws.exe 1000 16` | **400.70K msg/s** |
| gRPC unary over HTTP/2 h2c | `bench_grpc.exe 5000 16 multicore` | **220.84K req/s** |
| HTTP/3 GET `/health` | `h3_benchmark --connections 256 --client-workers 16 --concurrency 2 --requests 1000 --warmup 25 --runs 5` | **77.59K req/s**，P50 6.404 ms，P99 9.276 ms，**100.00%** |

HTTP/1.1 至 gRPC 行均为连续 3 轮均值：每轮每个 HTTP/HTTPS 协议均为
16,000/16,000 成功，每轮每个 WS/WSS 协议均为 16,000/16,000 完整回显，
每轮 gRPC 均为 80,000/80,000 unary 成功。逐轮结果保存在
[`testing/bench/results/windows-http-grpc-2026-08-05.md`](testing/bench/results/windows-http-grpc-2026-08-05.md)。
HTTP/3 行为同一台 Windows 机器连续 5 轮的均值：共 1,280,000/1,280,000
成功。它使用 256 条持久 QUIC 连接、每连接 2 条并发流；计时不包含 6,400
次 warmup 请求。连接启动斜坡仅发生在 warmup 前，用于避免 IOCP 的 UDP
握手突发；不会改变与 `oha` 对比所使用的连接数、流并发、请求数、响应或
成功判定。gRPC 正确性测试包含 Python `grpcio` 跨进程双向互操作测试。以上为本机 loopback 结果，实际性能会受 CPU 电源策略、TLS 库、worker 数和系统并发负载影响。

### MQTT 性能
Windows Release benchmark，硬件为 Intel Core i9-14900K，Visual Studio 2026，IOCP，本机 loopback，4 个 broker worker，8 个 publisher，QoS 0，`write_batch=16`：

| Benchmark | 命令 | 结果 |
|----------|---------|--------|
| MQTT QoS0 broker/client burst | `bench_mqtt.exe 20000 8 clientburst multi` | 平均约 128.18K msg/s，最高约 133.78K msg/s |

连续 5 轮均为 `160000 ok, 0 failed`。Broker 指标每轮均达到 `routed=160000`、`delivered=160000`。

## 快速开始

### 构建要求

**CMake 4.0+** 是 C++23 模块支持所必需的。

**Windows**: 最新 Visual Studio 2026，并启用 C++23 模块。

**Linux**: clang-21 + libc++ + liburing-dev。
```bash
wget https://apt.llvm.org/llvm.sh && chmod +x llvm.sh
sudo ./llvm.sh 21 all
sudo apt install libc++-21-dev libc++abi-21-dev liburing-dev
```

**macOS**: Homebrew LLVM 21+（系统 clang 不支持 C++23 模块）。
```bash
brew install llvm ninja cmake
export PATH="/opt/homebrew/opt/llvm/bin:$PATH"  # Apple Silicon
export PATH="/usr/local/opt/llvm/bin:$PATH"      # Intel Mac
```

### 克隆和构建

支持三种常用构建方式：

- **子模块/本地构建**：适合开发本仓库，使用 `3rdparty` 里的 Git submodule。
- **vcpkg manifest 构建**：适合让 vcpkg 统一安装依赖，Windows + VS 2026 推荐使用仓库自带的 `x64-windows-vs2026` overlay triplet。
- **Conan 构建/打包**：适合通过 Conan 分发和复用，`conan create` 可验证 recipe 的导出、隔离构建和打包流程。

GitHub Actions 在推送和拉取请求时构建 Windows、Linux、macOS 的
`cnetmod_core`；完整测试和互操作验证由手动触发工作流执行。

```bash
# 克隆仓库
git clone https://github.com/banderzhm/cnetmod.git
cd cnetmod

# 初始化子模块（第三方依赖所必需）
git submodule update --init --recursive

# 构建
cmake -B build -DCNETMOD_DEPENDENCY_MODE=system -DCNETMOD_BUILD_EXAMPLES=ON
cmake --build build

# 显式构建全部 cnetmod 目标
cmake --build build --target cnetmod_build_all

# Visual Studio 生成器构建 C++ modules 时建议使用单节点 MSBuild
cmake --build build --target cnetmod_build_all --config Debug
```

### 使用 vcpkg 构建

仓库已包含 `vcpkg.json`，安装了 vcpkg 的用户可以直接使用 manifest
mode 安装受支持的第三方依赖：

```bash
cmake -B build-vcpkg \
  -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" \
  -DCNETMOD_DEPENDENCY_MODE=vcpkg \
  -DCNETMOD_BUILD_EXAMPLES=ON
cmake --build build-vcpkg --target cnetmod_build_all
```

Windows 上如果同时安装了多个 Visual Studio，可以用仓库自带的 overlay
triplet 强制使用 Visual Studio 2026：

```bat
set VCPKG_ROOT=<path-to-vcpkg>
set VCPKG_VISUAL_STUDIO_PATH=<path-to-Visual-Studio-2026>

:: 可选：C 盘空间不足时，把 vcpkg 缓存放到其它盘
set X_VCPKG_REGISTRIES_CACHE=%USERPROFILE%\.cache\vcpkg\registries
set VCPKG_DOWNLOADS=%USERPROFILE%\.cache\vcpkg\downloads

%VCPKG_ROOT%\vcpkg.exe install --triplet x64-windows-vs2026 ^
  --overlay-triplets=cmake\vcpkg-triplets

cmake -S . -B build-vcpkg-vs2026 -G"Visual Studio 18 2026" ^
  -DCMAKE_TOOLCHAIN_FILE=%VCPKG_ROOT%/scripts/buildsystems/vcpkg.cmake ^
  -DCNETMOD_DEPENDENCY_MODE=vcpkg ^
  -DVCPKG_TARGET_TRIPLET=x64-windows-vs2026 ^
  -DVCPKG_OVERLAY_TRIPLETS=cmake/vcpkg-triplets

cmake --build build-vcpkg-vs2026 --config Release --target cnetmod_build_all
```

每个构建目录只能选择一种依赖模式：`system` 优先读取已安装的系统依赖，
缺失时使用已有的固定 `3rdparty` 子模块；Linux 上若仍缺少可选库，配置时
会显示 Arch、Ubuntu、CentOS 的安装命令。`vcpkg`、`conan` 分别要求对应
工具链，并从包目标取得托管依赖。
BoringSSL、simdjson 和 YAML C++23 模块门面在三种模式下都仍使用固定版本的
源码。切换模式时请新建构建目录。

### 使用 Conan 构建

仓库也包含 Conan 2 recipe：

```bash
conan install . --output-folder=build-conan --build=missing \
  -s build_type=Release -s compiler.cppstd=23
cmake --preset conan-default
cmake --build --preset conan-release --target cnetmod_core
```

Visual Studio 2026 需要 Conan 2.30+ 和 CMake 4.2+，这样才能识别 MSVC
195 和 `Visual Studio 18 2026` 生成器：

```bat
:: 可选：C 盘空间不足时，把 Conan cache 和临时目录放到其它盘
set CONAN_HOME=%USERPROFILE%\.conan2-vs2026
set TEMP=%USERPROFILE%\.cache\build-tmp
set TMP=%USERPROFILE%\.cache\build-tmp

conan --version
conan install . --output-folder=build-conan-vs2026 --build=missing ^
  -s build_type=Release ^
  -s compiler=msvc -s compiler.version=195 ^
  -s compiler.runtime=dynamic -s compiler.runtime_type=Release ^
  -s compiler.cppstd=23 ^
  -c tools.cmake.cmaketoolchain:generator="Visual Studio 18 2026"

cmake --preset conan-default
cmake --build --preset conan-release --target cnetmod_core

:: 可选：验证 recipe 的导出、隔离构建和打包流程
conan create . --build=missing -pr:h vs2026 -pr:b vs2026
```

默认 Conan recipe 会从 ConanCenter 安装 `pugixml`、`leveldb` 等依赖；
旧的 `cnetmod.json` 接口目前使用 simdjson 解析。
运行时直接编译固定版本的 simdjson 源码。
`mimalloc` 默认启用；如需关闭可传
`-o cnetmod/*:with_mimalloc=False`。`stdexec`
默认使用 `3rdparty/stdexec`；如果你的 Conan remote 提供上游 `p2300` 包，可以开启
`-o cnetmod/*:with_stdexec_package=True`。

构建系统会自动检测 MSVC 和 libc++ 的标准库模块路径。Windows 安装最新 Visual Studio 2026 后直接使用默认自动检测路径即可。Linux/macOS 如果检测失败，可手动指定：
```bash
# Linux/macOS with clang
cmake -B build \
  -DLIBCXX_MODULE_DIRS=/usr/lib/llvm-21/share/libc++/v1 \
  -DLIBCXX_INCLUDE_DIRS=/usr/lib/llvm-21/include/c++/v1
```

## 架构

**模块结构**: 纯 C++23 模块接口（`.cppm`），无头文件。平台特定实现在 `.cpp` 文件中通过 CMake 选择。

```
cnetmod.core          — socket、buffer、address、error、log、dns、ssl、serial_port
cnetmod.coro          — task、spawn、channel、mutex、semaphore、timer、cancel
cnetmod.io            — io_context + 平台后端（iocp、io_uring、epoll、kqueue）
cnetmod.executor      — async_op、server_context、scheduler、stdexec 桥接
cnetmod.protocol.tcp  — TCP acceptor/connector
cnetmod.protocol.udp  — UDP 异步 I/O
cnetmod.protocol.http — HTTP/1.1 + HTTP/2 + HTTP/3 客户端/服务器、路由器、中间件、QPACK
cnetmod.protocol.quic — QUIC 传输、TLS 1.3、连接迁移、多路径与拥塞控制
cnetmod.protocol.websocket — WebSocket 服务器
cnetmod.protocol.socks5 — SOCKS5 代理客户端 + 服务端
cnetmod.protocol.mqtt — MQTT broker + 客户端（v3.1.1 / v5.0）
cnetmod.protocol.kafka — Kafka 生产者、消费组、offset、幂等与事务
cnetmod.protocol.amqp091 — AMQP 0-9-1 / RabbitMQ 客户端、channel、confirm、恢复
cnetmod.protocol.amqp10 — AMQP 1.0 客户端、session、link、流控与 settlement
cnetmod.protocol.mysql — MySQL 异步客户端 + ORM
cnetmod.protocol.redis — Redis 异步客户端
cnetmod.protocol.raft — Raft 复制状态机、存储、传输、运行时、成员变更、快照
cnetmod.protocol.modbus — Modbus TCP/UDP/RTU 客户端 + 服务端
cnetmod.protocol.coap — CoAP UDP 客户端 + 服务端、数据报编解码、资源路由
cnetmod.protocol.openai — OpenAI API 客户端
cnetmod.protocol.http.middleware.*  — HTTP 中间件组件
cnetmod.utils         — 协议转换工具（字节序、CRC、十六进制、寄存器转换）
```

**调度器/执行器**: `io_context` 提供 `post(coroutine_handle<>)` 用于线程安全的任务提交。平台特定的 `wake()` 实现：
- Windows：`PostQueuedCompletionStatus` + 哨兵键
- Linux io_uring：非阻塞管道 + io_uring 读取
- Linux epoll：eventfd 排空触发
- macOS kqueue：管道排空触发

**协程原语**: `task<T>` 使用对称传输实现尾调用优化。`spawn()` 通过 `detached_task` 将急切协程桥接到调度器。

**异步操作**: 基于 RAII 的 async_op 基类，带平台特定的 overlap/submission 跟踪。完成回调通过 `post()` 恢复等待的协程。

## 设计理念

**为什么使用模块？** 零成本的无头文件构建模型。减少编译时间，更清晰的 API 表面。与 C++23 标准库方向一致。

**为什么使用协程？** 零开销的 async/await，无回调地狱。无栈协程编译为状态机，性能最优。

**为什么使用 io_uring/IOCP/kqueue？** 平台原生异步 I/O 提供最佳性能。io_uring 避免系统调用开销。IOCP 是 Windows 服务器的久经考验的选择。kqueue 是 macOS 的唯一选项。

**为什么使用 stdexec？** sender/receiver 的事实标准。支持与其他异步库组合。通过 `async_scope` 实现结构化并发。用于阻塞操作卸载（`blocking_invoke`）。

## 项目状态

cnetmod 是一个展示 C++23 模块和协程强大能力的现代网络库。它提供了 HTTP/1.1、HTTP/2、HTTP/3、MQTT、MySQL、WebSocket、Modbus、CoAP 等协议的生产级实现，全部基于零开销的 async/await 构建。

该库证明了 C++23 模块已经可以用于实际项目，并在 Linux、macOS 和 Windows 上提供完整的跨平台支持。

## 许可证

MITNC-1.0 许可证。详见 LICENSE 文件。
