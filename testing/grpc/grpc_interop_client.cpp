#include <cnetmod/config.hpp>
#include <cstdio>

import std;
import cnetmod.core.net_init;
import cnetmod.io.io_context;
import cnetmod.coro.task;
import cnetmod.coro.cancel;
import cnetmod.coro.generator;
import cnetmod.coro.spawn;
import cnetmod.protocol.http;
import cnetmod.protocol.grpc;

#include "grpc_test_context.hpp"

namespace cn = cnetmod;
namespace grpc = cnetmod::grpc;
namespace proto = cnetmod::grpc::proto;

static auto exchange_messages(grpc::stream_reader& read, const grpc::call_context&)
    -> grpc::response_stream
{
    for (unsigned i = 1; i <= 3; ++i) {
        grpc::byte_buffer request;
        const std::string name(i == 2 ? 80000 : 8, 'x');
        proto::append_string(request, 1, name);
        proto::append_uint64(request, 2, i);
        co_yield std::move(request);
        if (i == 3)
            co_return;  // The last reply must survive the upload half-close.
        auto reply = co_await read();
        if (!reply || !*reply) {
            co_yield std::unexpected(grpc::make_status(grpc::status_code::internal, "missing live reply"));
            co_return;
        }
        auto fields = proto::decode_message(**reply);
        auto* text = fields ? proto::find_first(*fields, 1) : nullptr;
        auto* seq = fields ? proto::find_first(*fields, 2) : nullptr;
        if (!text || proto::field_string(*text).value_or("") != "hello " + name ||
            !seq || proto::field_uint64(*seq).value_or(0) != i) {
            co_yield std::unexpected(grpc::make_status(grpc::status_code::internal, "wrong live reply"));
            co_return;
        }
    }
}

static auto run_client(cn::io_context& ctx, std::uint16_t port, int& exit_code)
    -> cn::task<void>
{
    cn::http::client_options http_opts;
    http_opts.version_pref = cn::http::http_version_preference::http2_only;
    http_opts.keep_alive = false;

    grpc::client client(ctx, std::format("http://127.0.0.1:{}", port),
                        grpc::client_options{.http = std::move(http_opts)});

    grpc::byte_buffer request;
    proto::append_string(request, 1, "cnetmod-client");
    proto::append_uint64(request, 2, 11);
    proto::append_bool(request, 3, true);

    auto response = co_await client.unary(grpc::unary_request{
        .service = "cnetmod.testing.grpc.EchoService",
        .method = "Say",
        .payload = std::move(request),
        .timeout = std::chrono::seconds{5},
    });

    if (!response) {
        std::println(stderr, "grpc call failed: {} {}", static_cast<int>(response.error().code),
                     response.error().message);
        exit_code = 1;
        ctx.stop();
        co_return;
    }

    auto fields = proto::decode_message(response->payload);
    if (!fields) {
        std::println(stderr, "invalid response protobuf");
        exit_code = 1;
        ctx.stop();
        co_return;
    }

    auto* message_field = proto::find_first(*fields, 1);
    auto* sequence_field = proto::find_first(*fields, 2);
    auto message = message_field ? proto::field_string(*message_field).value_or("") : "";
    auto sequence = sequence_field ? proto::field_uint64(*sequence_field).value_or(0) : 0;
    if (message != "hello cnetmod-client" || sequence != 11) {
        std::println(stderr, "unexpected response: message={} sequence={}", message, sequence);
        exit_code = 1;
        ctx.stop();
        co_return;
    }

    cn::cancel_token token;
    grpc::streaming_request chat;
    chat.service = "cnetmod.testing.grpc.EchoService";
    chat.method = "Chat";
    chat.timeout = std::chrono::seconds{6};
    auto final = co_await client.duplex(std::move(chat), exchange_messages, token);
    if (!final || final->messages.size() != 1) {
        exit_code = 1;
    } else {
        auto tail = proto::decode_message(final->messages.front());
        auto* seq = tail ? proto::find_first(*tail, 2) : nullptr;
        if (seq && proto::field_uint64(*seq).value_or(0) == 3)
            exit_code = 0;
    }
    ctx.stop();
}

int main(int argc, char** argv) {
    if (argc != 2 && argc != 3) {
        std::println(stderr, "usage: grpc_interop_client <port> [backend]");
        return 2;
    }

    std::uint16_t port = 0;
    auto port_text = std::string_view(argv[1]);
    auto [ptr, ec] = std::from_chars(port_text.data(), port_text.data() + port_text.size(), port);
    if (ec != std::errc{} || ptr != port_text.data() + port_text.size() || port == 0) {
        std::println(stderr, "invalid port");
        return 2;
    }

    cn::net_init net;
    auto ctx = test_context(argc == 3 ? argv[2] : "");
    if (!ctx) return 2;
    int exit_code = 1;
    cn::spawn(*ctx, run_client(*ctx, port, exit_code));
    ctx->run();
    return exit_code;
}
