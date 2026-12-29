# 用 cnetmod 编译第一个 HTTP 服务端和客户端

先在本机跑通一次 HTTP 请求。示例在 18080 端口启动服务端和客户端，完成请求后自行退出。

先按[安装文档](installation.md)准备工具链。Linux 使用 Clang 和匹配版本的 libc++、clang-scan-deps。macOS 使用 Homebrew LLVM。Windows 使用 Visual Studio 2026 开发者命令行。

```sh
git clone --recursive https://github.com/banderzhm/cnetmod.git
cd cnetmod
```

## Linux 与 macOS（Ninja）

```sh
cmake -S . -B build -G Ninja -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCNETMOD_ENABLE_HTTP=ON -DCNETMOD_BUILD_EXAMPLES=ON -DCNETMOD_BUILD_TESTS=ON -DCNETMOD_USE_MIMALLOC=OFF
cmake --build build --target example_http_demo test_http_parser test_http_router
./build/examples/http/example_http_demo
ctest --test-dir build -R '^(test_http_parser|test_http_router)$' --output-on-failure
```

首次构建使用系统分配器。如果启用 mimalloc，请确保它与项目使用同一套 C++ 标准库。切换编译器时请使用新的构建目录。

## Windows

```cmd
cmake -S . -B build -G "Visual Studio 18 2026" -A x64 -DCNETMOD_ENABLE_HTTP=ON -DCNETMOD_BUILD_EXAMPLES=ON -DCNETMOD_BUILD_TESTS=ON -DCNETMOD_USE_MIMALLOC=OFF
cmake --build build --config Release --target example_http_demo test_http_parser test_http_router -- /m:1
build\examples\http\Release\example_http_demo.exe
ctest --test-dir build -C Release -R "^(test_http_parser|test_http_router)$" --output-on-failure
```

## 检查结果

输出中应包含 HTTP 响应、正文和 `HTTP demo done.`。若监听失败，请检查 18080 端口是否空闲。以下文件展示了当前版本的模块导入、缓冲区生命周期和退出流程。

- [HTTP](../../examples/http/http_demo.cpp)
- [TCP Echo](../../examples/core/echo_server.cpp)
- [Timer](../../examples/core/timer_demo.cpp)
- [HTTP middleware](../../skill/http/http-middleware.md)
- [WebSocket](protocols/websocket.md)
- [HTTP/3](https://banderzhm.github.io/cnetmod/zh/http3/)
