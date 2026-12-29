# Build your first cnetmod HTTP server and client

Start with a loopback HTTP exchange. The example starts its own client and server on port 18080 and exits after completing the request.

Install the [platform toolchain](installation.md) first. On Linux use Clang with matching libc++ and clang-scan-deps. On macOS select Homebrew LLVM. On Windows use a Visual Studio 2026 developer shell.

```sh
git clone --recursive https://github.com/banderzhm/cnetmod.git
cd cnetmod
```

## Linux and macOS with Ninja

```sh
cmake -S . -B build -G Ninja -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCNETMOD_ENABLE_HTTP=ON -DCNETMOD_BUILD_EXAMPLES=ON -DCNETMOD_BUILD_TESTS=ON -DCNETMOD_USE_MIMALLOC=OFF
cmake --build build --target example_http_demo test_http_parser test_http_router
./build/examples/http/example_http_demo
ctest --test-dir build -R '^(test_http_parser|test_http_router)$' --output-on-failure
```

The first build uses the system allocator. If you enable mimalloc later, keep its C++ standard library consistent with the rest of the build. Use a new build directory when changing compilers.

## Windows

```cmd
cmake -S . -B build -G "Visual Studio 18 2026" -A x64 -DCNETMOD_ENABLE_HTTP=ON -DCNETMOD_BUILD_EXAMPLES=ON -DCNETMOD_BUILD_TESTS=ON -DCNETMOD_USE_MIMALLOC=OFF
cmake --build build --config Release --target example_http_demo test_http_parser test_http_router -- /m:1
build\examples\http\Release\example_http_demo.exe
ctest --test-dir build -C Release -R "^(test_http_parser|test_http_router)$" --output-on-failure
```

## Check the output

Look for the HTTP response, its body and the final `HTTP demo done.` line. If the listener cannot open, check that port 18080 is free. The following files show the exact imports, buffer lifetimes and shutdown paths in this checkout.

- [HTTP](../../examples/http/http_demo.cpp)
- [TCP Echo](../../examples/core/echo_server.cpp)
- [Timer](../../examples/core/timer_demo.cpp)
- [HTTP middleware](../../skill/http/http-middleware.md)
- [WebSocket](protocols/websocket.md)
- [HTTP/3](https://banderzhm.github.io/cnetmod/http3/)
