#include <cstdlib>
#include <boost/asio.hpp>
#include <array>
#include <cstddef>
namespace asio = boost::asio;
using tcp = asio::ip::tcp;

asio::awaitable<void> echo(tcp::socket client) {
    std::array<std::byte, 4096> data{};
    for (;;) {
        auto n = co_await client.async_read_some(asio::buffer(data), asio::use_awaitable);
        co_await asio::async_write(client, asio::buffer(data.data(), n), asio::use_awaitable);
    }
}

asio::awaitable<void> serve(asio::io_context& io, unsigned short port) {
    tcp::acceptor acc(io, {asio::ip::address_v4::loopback(), port}, true);
    for (;;) {
        auto c = co_await acc.async_accept(asio::use_awaitable);
        asio::co_spawn(io, echo(std::move(c)), asio::detached);
    }
}

int main(int, char** argv) {
    asio::io_context io;
    asio::co_spawn(io, serve(io, std::atoi(argv[1])), asio::detached);
    io.run();
}
