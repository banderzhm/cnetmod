#include <cstdlib>
#include <cnetmod/config.hpp>
import std;
import cnetmod.core;
import cnetmod.coro;
import cnetmod.io;
import cnetmod.executor;
import cnetmod.protocol.tcp;
namespace cn = cnetmod;

auto echo(cn::io_context& io, cn::socket client) -> cn::task<void> {
    std::array<std::byte, 4096> data{};
    for (;;) {
        auto n = co_await cn::async_read(io, client, cn::buffer(data));
        if (!n || !*n) co_return;
        std::size_t sent = 0;
        while (sent < *n) {
            auto w = co_await cn::async_write(io, client,
                cn::const_buffer{data.data() + sent, *n - sent});
            if (!w || !*w) co_return;
            sent += *w;
        }
    }
}

auto serve(cn::io_context& io, unsigned short port) -> cn::task<void> {
    cn::tcp::acceptor acc(io);
    if (!acc.open(cn::endpoint{cn::ipv4_address::loopback(), port},
                  {.reuse_address = true})) std::exit(1);
    for (;;) {
        auto c = co_await cn::async_accept(io, acc.native_socket());
        if (!c) std::exit(2);
        cn::spawn(io, echo(io, std::move(*c)));
    }
}

int main(int, char** argv) {
    cn::net_init net;
    auto io = cn::make_io_context();
    cn::spawn(*io, serve(*io, std::atoi(argv[1])));
    io->run();
}
