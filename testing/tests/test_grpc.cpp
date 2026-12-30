#include "test_framework.hpp"

import std;
import cnetmod.core.net_init;
import cnetmod.core.socket;
import cnetmod.coro.cancel;
import cnetmod.coro.generator;
import cnetmod.coro.spawn;
import cnetmod.coro.task;
import cnetmod.io.io_context;
import cnetmod.instrumentation.metric;
import cnetmod.instrumentation.tracing;
import cnetmod.protocol.grpc;
import cnetmod.protocol.grpc.governance.server_policy;
import cnetmod.protocol.http;
import cnetmod.protocol.http.v2.session;
import cnetmod.protocol.http.middleware.tracing;
import cnetmod.observability.grpc;
import cnetmod.observability.grpc_server;

using namespace cnetmod::grpc;

namespace {
auto no_op_grpc_handler(cnetmod::http::request_context&) -> cnetmod::task<void>
{
    co_return;
}
} // namespace

TEST(grpc_frame_roundtrip)
{
    std::array<std::byte, 3> payload{std::byte{1}, std::byte{2}, std::byte{3}};
    auto encoded = encode_frame(payload);
    ASSERT_TRUE(encoded.has_value());
    ASSERT_EQ(encoded->size(), std::size_t{8});

    auto decoded = decode_frames(*encoded);
    ASSERT_TRUE(decoded.has_value());
    ASSERT_EQ(decoded->size(), std::size_t{1});
    ASSERT_FALSE(decoded->front().compressed);
    ASSERT_EQ(decoded->front().payload.size(), std::size_t{3});
}

TEST(grpc_stream_decoder_handles_partial_frames)
{
    std::array<std::byte, 2> payload{std::byte{0xaa}, std::byte{0xbb}};
    auto encoded = encode_frame(payload);
    ASSERT_TRUE(encoded.has_value());

    stream_decoder decoder;
    auto first = decoder.feed(std::span<const std::byte>{encoded->data(), 3});
    ASSERT_TRUE(first.has_value());
    ASSERT_EQ(first->size(), std::size_t{0});

    auto second = decoder.feed(std::span<const std::byte>{encoded->data() + 3, encoded->size() - 3});
    ASSERT_TRUE(second.has_value());
    ASSERT_EQ(second->size(), std::size_t{1});
    ASSERT_EQ(second->front().payload.size(), std::size_t{2});
}

TEST(grpc_stream_decoder_rejects_oversized_incomplete_frame)
{
    stream_decoder decoder(8);
    std::array<std::byte, 5> oversized_header{
        std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{9}};

    auto decoded = decoder.feed(oversized_header);
    ASSERT_FALSE(decoded.has_value());
    ASSERT_EQ(decoded.error(), std::make_error_code(std::errc::message_size));
    ASSERT_EQ(decoder.buffered_bytes(), std::size_t{0});
}

TEST(grpc_stream_limit_is_per_payload_even_when_frames_share_a_chunk)
{
    message_stream_decoder decoder(codec_options{.max_message_bytes = 2});
    byte_buffer data{std::byte{1}, std::byte{2}};
    auto frame = encode_frame(data);
    ASSERT_TRUE(frame.has_value());
    auto combined = *frame;
    combined.insert(combined.end(), frame->begin(), frame->end());
    auto pair = decoder.feed(combined);
    ASSERT_TRUE(pair.has_value());
    ASSERT_EQ(pair->size(), std::size_t{2});
    combined[4] = std::byte{3};
    auto large = decoder.feed(combined);
    ASSERT_FALSE(large.has_value());
    ASSERT_TRUE(large.error().code == status_code::resource_exhausted);
}

TEST(grpc_message_stream_decoder_emits_complete_messages_only)
{
    std::array<std::byte, 2> payload{std::byte{0x11}, std::byte{0x22}};
    message_stream_encoder encoder;
    auto encoded = encoder.encode(payload);
    ASSERT_TRUE(encoded.has_value());

    message_stream_decoder decoder;
    auto first = decoder.feed(std::span<const std::byte>{encoded->data(), 2});
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(first->empty());
    ASSERT_EQ(decoder.buffered_bytes(), std::size_t{2});

    auto second = decoder.feed(std::span<const std::byte>{encoded->data() + 2, encoded->size() - 2});
    ASSERT_TRUE(second.has_value());
    ASSERT_EQ(second->size(), std::size_t{1});
    ASSERT_TRUE(std::ranges::equal(second->front(), payload));
}

TEST(grpc_service_path)
{
    ASSERT_EQ(service_path("demo.Echo", "Say"), std::string("/demo.Echo/Say"));
}

TEST(grpc_status_response_uses_trailers)
{
    auto resp = make_status_response(status{
        .code = status_code::unavailable,
        .message = "backend down",
        .trailers = {{"retry-info", "later"}},
    });

    ASSERT_EQ(resp.get_header("Content-Type"), std::string_view("application/grpc"));
    ASSERT_TRUE(resp.get_header("grpc-status").empty());
    ASSERT_EQ(resp.trailers().at("grpc-status"), std::string("14"));
    ASSERT_EQ(resp.trailers().at("grpc-message"), std::string("backend down"));
    ASSERT_EQ(resp.trailers().at("retry-info"), std::string("later"));
    ASSERT_EQ(static_cast<int>(status_from_response(resp).code),
        static_cast<int>(status_code::unavailable));
}

TEST(grpc_health_codec_roundtrip)
{
    auto req = health::encode_request("demo.Echo");
    auto decoded_req = health::decode_request(req);
    ASSERT_TRUE(decoded_req.has_value());
    ASSERT_EQ(*decoded_req, std::string("demo.Echo"));

    auto resp = health::encode_response(health::serving_status::serving);
    auto decoded_resp = health::decode_response(resp);
    ASSERT_TRUE(decoded_resp.has_value());
    ASSERT_EQ(static_cast<int>(*decoded_resp),
        static_cast<int>(health::serving_status::serving));
}

TEST(grpc_compressed_frames_are_rejected_without_opt_in)
{
    std::array<std::byte, 3> payload{std::byte{1}, std::byte{2}, std::byte{3}};
    auto frame = encode_frame(payload, true);
    ASSERT_TRUE(frame.has_value());

    auto decoded = decode_frames(*frame);
    ASSERT_TRUE(decoded.has_value());
    auto messages = frames_to_messages(*decoded, codec_options{
                                                     .compression = compression_algorithm::gzip,
                                                     .accept_compressed = false,
                                                     .max_message_bytes = 1024,
                                                 });
    ASSERT_FALSE(messages.has_value());
    ASSERT_EQ(static_cast<int>(messages.error().code),
        static_cast<int>(status_code::unimplemented));
}

#ifdef CNETMOD_HAS_ZLIB
TEST(grpc_gzip_frame_roundtrip)
{
    byte_buffer payload;
    for (int i = 0; i < 256; ++i)
    {
        payload.push_back(static_cast<std::byte>('a' + (i % 3)));
    }
    std::vector<byte_buffer> messages{payload};

    auto encoded = encode_frames(messages, compression_algorithm::gzip);
    ASSERT_TRUE(encoded.has_value());
    ASSERT_EQ(std::to_integer<int>(encoded->front()), 1);

    auto frames = decode_frames(*encoded);
    ASSERT_TRUE(frames.has_value());
    ASSERT_TRUE(frames->front().compressed);

    auto decoded = frames_to_messages(*frames, codec_options{
                                                   .compression = compression_algorithm::gzip,
                                                   .accept_compressed = true,
                                                   .max_message_bytes = 4096,
                                               });
    ASSERT_TRUE(decoded.has_value());
    ASSERT_EQ(decoded->size(), std::size_t{1});
    ASSERT_EQ(decoded->front().size(), payload.size());
    ASSERT_TRUE(std::ranges::equal(decoded->front(), payload));
}
#endif

#ifdef CNETMOD_HAS_BROTLI
TEST(grpc_brotli_frame_roundtrip)
{
    byte_buffer payload;
    for (int i = 0; i < 256; ++i)
        payload.push_back(static_cast<std::byte>('a' + (i % 3)));
    std::vector<byte_buffer> messages{payload};
    auto encoded = encode_frames(messages, compression_algorithm::brotli);
    ASSERT_TRUE(encoded.has_value());
    auto frames = decode_frames(*encoded);
    ASSERT_TRUE(frames.has_value());
    auto decoded = frames_to_messages(*frames, codec_options{
                                                   .compression = compression_algorithm::brotli,
                                                   .accept_compressed = true,
                                                   .max_message_bytes = 4096,
                                               });
    ASSERT_TRUE(decoded.has_value());
    ASSERT_TRUE(std::ranges::equal(decoded->front(), payload));
}
#endif

#ifdef CNETMOD_HAS_ZSTD
TEST(grpc_zstd_frame_roundtrip)
{
    byte_buffer payload;
    for (int i = 0; i < 256; ++i)
        payload.push_back(static_cast<std::byte>('a' + (i % 3)));
    std::vector<byte_buffer> messages{payload};
    auto encoded = encode_frames(messages, compression_algorithm::zstd);
    ASSERT_TRUE(encoded.has_value());
    auto frames = decode_frames(*encoded);
    ASSERT_TRUE(frames.has_value());
    auto decoded = frames_to_messages(*frames, codec_options{
                                                   .compression = compression_algorithm::zstd,
                                                   .accept_compressed = true,
                                                   .max_message_bytes = 4096,
                                               });
    ASSERT_TRUE(decoded.has_value());
    ASSERT_TRUE(std::ranges::equal(decoded->front(), payload));
}
#endif

TEST(grpc_metadata_size_and_compression_helpers)
{
    metadata md;
    md.emplace("authorization", "Bearer token");
    md.emplace("x-trace-id", "abc");
    ASSERT_TRUE(metadata_wire_size(md) >= std::size_t{30});
    ASSERT_EQ(metadata_value(md, "Authorization"), std::string_view("Bearer token"));
    ASSERT_TRUE(accepts_compression("identity, gzip", compression_algorithm::gzip));
    ASSERT_FALSE(accepts_compression("identity", compression_algorithm::gzip));
    ASSERT_EQ(static_cast<int>(compression_from_header("gzip").value()),
        static_cast<int>(compression_algorithm::gzip));
}

TEST(grpc_trace_context_is_explicit_and_single_valued)
{
    const auto parent = cnetmod::http::tracing::parse_traceparent(
        "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01",
        "vendor=value");
    ASSERT_TRUE(parent.has_value());
    metadata md{{"traceparent", "stale"}, {"tracestate", "stale"}};
    const auto child = inject_trace_context(md, *parent);
    ASSERT_EQ(child.trace_id, parent->trace_id);
    ASSERT_NE(child.span_id, parent->span_id);
    ASSERT_EQ(md.count("traceparent"), std::size_t{1});
    ASSERT_EQ(md.count("tracestate"), std::size_t{1});
    const auto extracted = extract_trace_context(md);
    ASSERT_TRUE(extracted.has_value());
    ASSERT_EQ(extracted->trace_id, child.trace_id);
    ASSERT_EQ(extracted->span_id, child.span_id);
    ASSERT_EQ(extracted->tracestate, "vendor=value");
}

TEST(grpc_reflection_lists_services)
{
    std::vector<std::string> services{
        "cnetmod.testing.grpc.EchoService",
        "grpc.health.v1.Health",
    };
    auto req = reflection::encode_list_services_request();
    auto decoded_req = reflection::decode_request(req);
    ASSERT_TRUE(decoded_req.has_value());
    ASSERT_EQ(static_cast<int>(decoded_req->kind),
        static_cast<int>(reflection::request_kind::list_services));

    auto resp = reflection::encode_list_services_response(
        req, std::span<const std::string>{services.data(), services.size()});
    auto decoded_resp = reflection::decode_list_services_response(resp);
    ASSERT_TRUE(decoded_resp.has_value());
    ASSERT_EQ(decoded_resp->size(), std::size_t{2});
    ASSERT_TRUE(std::ranges::find(*decoded_resp, "cnetmod.testing.grpc.EchoService") != decoded_resp->end());
    ASSERT_TRUE(std::ranges::find(*decoded_resp, "grpc.health.v1.Health") != decoded_resp->end());
}

TEST(grpc_router_options_are_configurable)
{
    service_router router(server_options{
        .max_receive_message_bytes = 1024,
        .max_send_message_bytes = 2048,
        .max_metadata_bytes = 128,
        .accept_gzip = false,
    });
    ASSERT_EQ(router.options().max_receive_message_bytes, std::size_t{1024});
    ASSERT_EQ(router.options().max_send_message_bytes, std::size_t{2048});
    ASSERT_EQ(router.options().max_metadata_bytes, std::size_t{128});
    ASSERT_FALSE(router.options().accept_gzip);
}

TEST(grpc_borrowed_headers_preserve_metadata_and_last_duplicate_timeout)
{
    const std::array<cnetmod::http::request_header_view, 7> views{{
        {"Content-Type", "application/grpc"}, {"TE", "trailers"},
        {"X-Token", "first"}, {"x-token", "last"},
        {"grpc-timeout", "1S"}, {"Grpc-Timeout", "23m"}, {"grpc-status", "0"}}};
    cnetmod::http::header_map owning;
    for (const auto& header : views)
        owning[std::string{header.name}] = header.value;
    const auto borrowed = metadata_from_headers(std::span{views});
    ASSERT_TRUE(borrowed == metadata_from_headers(owning));
    ASSERT_EQ(metadata_value(borrowed, "x-token"), std::string_view{"last"});
    ASSERT_EQ(borrowed.size(), std::size_t{2});
    ASSERT_EQ(metadata_wire_size(std::span{views}), metadata_wire_size(borrowed));
    ASSERT_EQ(timeout_from_headers(std::span{views}), std::chrono::milliseconds{23});
    ASSERT_EQ(timeout_from_headers(std::span{views}), timeout_from_headers(owning));
    ASSERT_TRUE(header_value(owning, "missing").empty());
    ASSERT_EQ(header_value(owning, "X-TOKEN"), std::string_view{"last"});
}

TEST(grpc_payload_only_adapter_keeps_limits_interceptors_and_admission)
{
    auto io = cnetmod::make_io_context();
    cnetmod::socket socket;
    std::array<cnetmod::http::request_header_view, 3> headers{{{"content-type", "application/grpc"}, {"x-token", "secret"}, {"grpc-timeout", "1S"}}};
    auto frame = encode_frame(byte_buffer{std::byte{1}, std::byte{2}, std::byte{3}});
    ASSERT_TRUE(frame.has_value());
    const std::string_view body{reinterpret_cast<const char*>(frame->data()), frame->size()};
    std::size_t calls{}, intercepted{};
    service_router router;
    router.add_unary_sync("demo.Payload", "Echo", [&](std::span<const std::byte> payload) -> std::expected<byte_buffer, status>
        {
            ++calls;
            return byte_buffer{payload.begin(), payload.end()};
        });
    auto handler = router.make_http_sync_handler();
    const auto invoke = [&](std::string_view method = "POST",
                            std::string_view path = "/demo.Payload/Echo")
    {
        cnetmod::http::response output;
        cnetmod::http::request_context context{*io, socket, method, path,
            std::span{headers}, body, output, {}};
        handler(context);
        return output;
    };
    headers[2].value = "0n";
    // Preserve this API's existing zero-means-unlimited timeout convention.
    ASSERT_EQ(invoke().trailers().at("grpc-status"), std::string{"0"});
    ASSERT_EQ(calls, std::size_t{1});
    calls = 0;
    headers[2].value = "1S";
    ASSERT_EQ(invoke().trailers().at("grpc-status"), std::string{"0"});
    ASSERT_EQ(calls, std::size_t{1});
    router.set_options(server_options{.max_metadata_bytes = 0});
    ASSERT_EQ(invoke().trailers().at("grpc-status"), std::string{"8"});
    ASSERT_EQ(calls, std::size_t{1});
    router.set_options(server_options{.max_receive_message_bytes = 2});
    ASSERT_EQ(invoke().trailers().at("grpc-status"), std::string{"8"});
    ASSERT_EQ(calls, std::size_t{1});
    router.set_options(server_options{.max_send_message_bytes = 2});
    ASSERT_EQ(invoke().trailers().at("grpc-status"), std::string{"8"});
    ASSERT_EQ(calls, std::size_t{2});
    router.set_options(server_options{.interceptors = {
                                          [&](const call_context& call) -> std::expected<void, status>
                                          {
                                              ++intercepted;
                                              ASSERT_EQ(call.service, std::string{"demo.Payload"});
                                              ASSERT_EQ(call.method, std::string{"Echo"});
                                              ASSERT_EQ(call.path, std::string{"/demo.Payload/Echo"});
                                              ASSERT_EQ(metadata_value(call.headers, "x-token"), std::string_view{"secret"});
                                              ASSERT_NE(call.started.time_since_epoch(), std::chrono::steady_clock::duration::zero());
                                              return {};
                                          }}});
    ASSERT_EQ(invoke().trailers().at("grpc-status"), std::string{"0"});
    ASSERT_EQ(intercepted, std::size_t{1});
    ASSERT_EQ(invoke("GET").trailers().at("grpc-status"), std::string{"3"});
    auto policy = std::make_shared<governance::server_policy>(
        governance::server_policy_options{.max_concurrent_calls = 0});
    router.set_options(server_options{.governance = policy});
    const auto before_admission = calls;
    ASSERT_EQ(invoke().trailers().at("grpc-status"), std::string{"8"});
    ASSERT_EQ(invoke("POST", "/demo.Payload/Missing").trailers().at("grpc-status"), std::string{"8"});
    ASSERT_EQ(calls, before_admission);
}

TEST(grpc_h2_adapter_uses_shared_protocol_pipeline_and_falls_back)
{
    service_router router;
    router.add_unary_sync("demo.H2", "Echo", [](std::span<const std::byte> payload) -> std::expected<byte_buffer, status>
        {
            return byte_buffer{payload.begin(), payload.end()};
        });
    auto filter = router.make_h2_request_filter();
    auto handler = router.make_h2_sync_handler();
    cnetmod::http::v2::server_request request{
        .stream_id = 1,
        .headers = {{":method", "POST"}, {":scheme", "http"}, {":path", "/demo.H2/Echo"},
            {"content-type", "application/grpc"}},
        .body = *encode_frame(byte_buffer{std::byte{42}})};
    cnetmod::cancel_token cancellation;
    ASSERT_TRUE(filter(request.headers));
    auto response = handler(request, cancellation);
    ASSERT_TRUE(response.has_value());
    ASSERT_EQ(response->status, std::uint32_t{200});
    ASSERT_FALSE(response->automatic_content_length);
    ASSERT_EQ(response->static_headers.fields().size(), std::size_t{1});
    ASSERT_EQ(response->static_trailers.fields().front().name, std::string{"grpc-status"});
    ASSERT_EQ(response->static_trailers.fields().front().value, std::string{"0"});
    auto frames = decode_frames(std::as_bytes(std::span{response->body_text}));
    ASSERT_TRUE(frames.has_value());
    ASSERT_TRUE(frames->front().payload == byte_buffer{std::byte{42}});
    request.headers[0].value = "GET";
    response = handler(request, cancellation);
    const auto code = std::ranges::find_if(response->trailers,
        [](const auto& header)
        {
            return header.name == "grpc-status";
        });
    ASSERT_TRUE(code != response->trailers.end());
    ASSERT_EQ(code->value, std::string{"3"});
    request.headers[0].value = "POST";
    request.headers[2].value = "/demo.H2/Missing";
    ASSERT_FALSE(filter(request.headers));
    ASSERT_FALSE(handler(request, cancellation).has_value());
    request.headers[2].value = "/demo.H2/Echo";
    for (int index = 0; index < 34; ++index)
        request.headers.push_back({"x-extra-" + std::to_string(index), "value"});
    ASSERT_FALSE(filter(request.headers));
    ASSERT_FALSE(handler(request, cancellation).has_value());
}

TEST(grpc_sync_adapter_preserves_protocol_validation_and_compression)
{
    auto io = cnetmod::make_io_context();
    cnetmod::socket socket;
    std::size_t calls{}, intercepted{};
    service_router router{server_options{.max_receive_message_bytes = 64,
        .max_send_message_bytes = 64,
        .interceptors = {[&](const call_context& call) -> std::expected<void, status>
            {
                ++intercepted;
                ASSERT_EQ(call.service, std::string{"demo.Echo"});
                return {};
            }}}};
    router.add_unary_sync("demo.Echo", "Say", [&](std::span<const std::byte> input,
        const call_context&) -> std::expected<byte_buffer, status>
        {
            ++calls;
            return byte_buffer{input.begin(), input.end()};
        });
    auto handler = router.make_http_sync_handler();
    const byte_buffer payload{std::byte{1}, std::byte{2}, std::byte{3}};
    const auto invoke = [&](std::string_view body, cnetmod::http::header_map headers)
    {
        cnetmod::http::response output;
        cnetmod::http::request_context context{*io, socket, "POST", "/demo.Echo/Say",
            headers, body, output, {}};
        handler(context);
        return output;
    };
    auto encoded = encode_frame(payload);
    ASSERT_TRUE(encoded.has_value());
    auto wire = std::string_view{reinterpret_cast<const char*>(encoded->data()), encoded->size()};
    auto response = invoke(wire, {{"content-type", "application/grpc"}});
    ASSERT_EQ(response.trailers().at("grpc-status"), std::string{"0"});
    auto decoded = decode_frames(std::span<const std::byte>{
        reinterpret_cast<const std::byte*>(response.body().data()), response.body().size()});
    ASSERT_TRUE(decoded.has_value());
    ASSERT_TRUE(std::ranges::equal(decoded->front().payload, payload));
    ASSERT_EQ(calls, std::size_t{1});
    ASSERT_EQ(intercepted, std::size_t{1});
    response = invoke(wire, {{"content-type", "text/plain"}});
    ASSERT_EQ(response.trailers().at("grpc-status"), std::string{"3"});
    response = invoke(wire.substr(0, wire.size() - 1), {{"content-type", "application/grpc"}});
    ASSERT_EQ(response.trailers().at("grpc-status"), std::string{"3"});
    response = invoke(wire, {{"content-type", "application/grpc"}, {"grpc-encoding", "unsupported"}});
    ASSERT_EQ(response.trailers().at("grpc-status"), std::string{"12"});
    ASSERT_EQ(calls, std::size_t{1});
#ifdef CNETMOD_HAS_ZLIB
    auto compressed = encode_frames(std::vector<byte_buffer>{payload}, compression_algorithm::gzip);
    ASSERT_TRUE(compressed.has_value());
    response = invoke(std::string_view{reinterpret_cast<const char*>(compressed->data()), compressed->size()},
        {{"content-type", "application/grpc"}, {"grpc-encoding", "gzip"}});
    ASSERT_EQ(response.trailers().at("grpc-status"), std::string{"0"});
    ASSERT_EQ(calls, std::size_t{2});
#endif
    router.add_unary("demo.Echo", "Async", [&](std::span<const std::byte>, const call_context&)
        -> cnetmod::task<std::expected<byte_buffer, status>>
        {
            ++calls;
            co_return byte_buffer{};
        });
    cnetmod::http::response asynchronous;
    cnetmod::http::header_map headers{{"content-type", "application/grpc"}};
    cnetmod::http::request_context async_context{*io, socket, "POST", "/demo.Echo/Async",
        headers, wire, asynchronous, {}};
    const auto calls_before = calls;
    handler(async_context);
    ASSERT_EQ(asynchronous.trailers().at("grpc-status"), std::string{"12"});
    ASSERT_EQ(calls, calls_before);
}

TEST(disabled_grpc_server_observation_returns_the_original_handler)
{
    cnetmod::http::handler_fn raw{no_op_grpc_handler};
    auto decorated = cnetmod::observability::grpc_server_handler(raw, {}, {});
    const auto target = decorated.target<decltype(&no_op_grpc_handler)>();
    ASSERT_TRUE(target != nullptr);
    ASSERT_TRUE(*target == &no_op_grpc_handler);
}

TEST(grpc_server_observation_extracts_remote_context_and_records_rpc_status)
{
    auto io = cnetmod::make_io_context();
    cnetmod::socket socket;
    cnetmod::http::response response;
    cnetmod::http::header_map headers{
        {"traceparent", "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01"},
        {"tracestate", "vendor=value"},
    };
    cnetmod::http::request_context context{*io, socket, "POST", "/demo.Echo/Say",
        headers, {}, response, {}};
    ASSERT_EQ(context.get_header("traceparent"),
        "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01");
    std::vector<cnetmod::instrumentation::completed_span> spans;
    std::vector<cnetmod::instrumentation::metric_measurement> measurements;
    cnetmod::http::handler_fn raw = [](cnetmod::http::request_context& request)
        -> cnetmod::task<void>
    {
        request.resp() = cnetmod::grpc::make_status_response({
            .code = cnetmod::grpc::status_code::unavailable,
            .message = "backend unavailable",
        });
        co_return;
    };
    const auto observed = cnetmod::observability::grpc_server_handler(raw, [&](const cnetmod::instrumentation::completed_span& span)
        {
            spans.push_back(span);
        },
        [&](cnetmod::instrumentation::metric_measurement measurement)
        {
            measurements.push_back(std::move(measurement));
        });

    cnetmod::sync_wait(observed(context));

    ASSERT_EQ(spans.size(), std::size_t{1});
    ASSERT_EQ(spans.front().context.trace_id, "4bf92f3577b34da6a3ce929d0e0e4736");
    ASSERT_EQ(spans.front().parent_span_id, "00f067aa0ba902b7");
    ASSERT_TRUE(spans.front().kind == cnetmod::instrumentation::span_kind::server);
    ASSERT_EQ(spans.front().name, "grpc.server demo.Echo/Say");
    ASSERT_TRUE(spans.front().result.status == cnetmod::instrumentation::operation_status::error);
    ASSERT_EQ(measurements.size(), std::size_t{1});
    ASSERT_EQ(measurements.front().name, "rpc.server.duration");
    const auto status = std::ranges::find_if(measurements.front().attributes,
        [](const auto& attribute)
        {
            return attribute.first == "rpc.grpc.status_code";
        });
    ASSERT_TRUE(status != measurements.front().attributes.end());
    ASSERT_EQ(status->second, "14");
}

TEST(grpc_server_observation_contains_exporter_failures)
{
    auto io = cnetmod::make_io_context();
    cnetmod::socket socket;
    cnetmod::http::response response;
    cnetmod::http::header_map headers;
    cnetmod::http::request_context context{*io, socket, "POST", "/demo.Echo/Say",
        headers, {}, response, {}};
    cnetmod::http::handler_fn raw = [](cnetmod::http::request_context& request)
        -> cnetmod::task<void>
    {
        request.resp() = cnetmod::grpc::make_status_response({
            .code = cnetmod::grpc::status_code::ok,
        });
        co_return;
    };
    const auto observed = cnetmod::observability::grpc_server_handler(raw, [](const cnetmod::instrumentation::completed_span&)
        {
            throw std::runtime_error("span export failed");
        },
        [](cnetmod::instrumentation::metric_measurement)
        {
            throw std::runtime_error("metric export failed");
        });

    cnetmod::sync_wait(observed(context));

    ASSERT_EQ(context.resp().trailers().at("grpc-status"), "0");
}

TEST(grpc_client_observation_owns_metric_metadata_for_every_call_shape)
{
    auto io = cnetmod::make_io_context();
    cnetmod::grpc::client raw{*io, "invalid://grpc-observation"};
    std::vector<cnetmod::instrumentation::completed_span> spans;
    std::vector<cnetmod::instrumentation::metric_measurement> measurements;
    cnetmod::observability::instrumented_grpc_client observed{raw,
        [&](const cnetmod::instrumentation::completed_span& span)
        {
            spans.push_back(span);
        },
        [&](cnetmod::instrumentation::metric_measurement measurement)
        {
            measurements.push_back(std::move(measurement));
        }};
    const auto parent = cnetmod::instrumentation::new_root_context();
    const std::string service{"example.observation.LongServiceName"};
    const std::string method{"LongMethodNameThatOutlivesTheMovedRequest"};
    const auto unary = [&]
    {
        return cnetmod::grpc::unary_request{.service = service, .method = method};
    };
    const auto streaming = [&]
    {
        return cnetmod::grpc::streaming_request{.service = service, .method = method};
    };

    ASSERT_FALSE(cnetmod::sync_wait(observed.unary(unary(), parent)).has_value());
    ASSERT_FALSE(cnetmod::sync_wait(observed.client_streaming(streaming(), parent)).has_value());
    ASSERT_FALSE(cnetmod::sync_wait(observed.server_streaming(unary(), parent)).has_value());
    ASSERT_FALSE(cnetmod::sync_wait(observed.bidi_streaming(streaming(), parent)).has_value());

    ASSERT_EQ(spans.size(), std::size_t{4});
    ASSERT_EQ(measurements.size(), std::size_t{4});
    for (const auto& span : spans)
    {
        ASSERT_EQ(span.context.trace_id, parent.trace_id);
        ASSERT_EQ(span.parent_span_id, parent.span_id);
        ASSERT_TRUE(span.kind == cnetmod::instrumentation::span_kind::client);
    }
    for (const auto& measurement : measurements)
    {
        ASSERT_EQ(measurement.name, "rpc.client.duration");
        const auto service_attribute = std::ranges::find_if(measurement.attributes,
            [](const auto& attribute)
            {
                return attribute.first == "rpc.service";
            });
        const auto method_attribute = std::ranges::find_if(measurement.attributes,
            [](const auto& attribute)
            {
                return attribute.first == "rpc.method";
            });
        ASSERT_TRUE(service_attribute != measurement.attributes.end());
        ASSERT_TRUE(method_attribute != measurement.attributes.end());
        ASSERT_EQ(service_attribute->second, service);
        ASSERT_EQ(method_attribute->second, method);
    }
}

TEST(grpc_client_observation_preserves_cancelled_terminal_status)
{
    auto io = cnetmod::make_io_context();
    cnetmod::grpc::client raw{*io, "invalid://grpc-observation"};
    std::vector<cnetmod::instrumentation::completed_span> spans;
    std::vector<cnetmod::instrumentation::metric_measurement> measurements;
    cnetmod::observability::instrumented_grpc_client observed{raw,
        [&](const cnetmod::instrumentation::completed_span& span)
        {
            spans.push_back(span);
        },
        [&](cnetmod::instrumentation::metric_measurement measurement)
        {
            measurements.push_back(std::move(measurement));
        }};
    cnetmod::cancel_token cancellation;
    cancellation.cancel();
    const auto result = cnetmod::sync_wait(observed.unary({
                                                              .service = "example.observation.Service",
                                                              .method = "CancelledPath",
                                                          },
        cnetmod::instrumentation::new_root_context(), cancellation));

    ASSERT_FALSE(result.has_value());
    ASSERT_TRUE(result.error().code == cnetmod::grpc::status_code::cancelled);
    ASSERT_EQ(spans.size(), std::size_t{1});
    ASSERT_TRUE(spans.front().result.status ==
        cnetmod::instrumentation::operation_status::cancelled);
    ASSERT_EQ(measurements.size(), std::size_t{1});
    const auto status = std::ranges::find_if(measurements.front().attributes,
        [](const auto& attribute)
        {
            return attribute.first == "rpc.grpc.status_code";
        });
    ASSERT_TRUE(status != measurements.front().attributes.end());
    ASSERT_EQ(status->second, "1");
}

TEST(grpc_client_server_stream_messages_async_generator_yields_lazily)
{
    cnetmod::net_init network;
    auto io = cnetmod::make_io_context();
    cnetmod::grpc::service_router grpc_router;
    grpc_router.add_server_streaming("example.Stream", "Ticks",
        [](std::span<const std::byte>, const call_context&)
            -> cnetmod::task<std::expected<std::vector<byte_buffer>, status>>
        {
            std::vector<byte_buffer> out;
            for (std::uint8_t v : {std::uint8_t{11}, std::uint8_t{22}, std::uint8_t{33}})
                out.push_back(byte_buffer{std::byte{v}});
            co_return out;
        });

    cnetmod::http::router http_router;
    http_router.post("/example.Stream/Ticks", grpc_router.make_http_handler());
    cnetmod::http::server http_server{*io};
    http_server.set_router(std::move(http_router));
    ASSERT_TRUE(http_server.listen("127.0.0.1", 0, {.reuse_address = true}, 1024).has_value());
    const auto endpoint = http_server.local_endpoint();
    ASSERT_TRUE(endpoint.has_value());
    const auto port = endpoint->port();
    ASSERT_TRUE(port != 0);

    std::vector<std::uint8_t> received;
    std::string stream_error;
    auto listener = http_server.run();
    listener.handle().resume();
    auto run_client = [&]() -> cnetmod::task<void>
    {
        cnetmod::grpc::client cli{*io, std::format("http://127.0.0.1:{}", port),
            cnetmod::http::client_options{
                .version_pref = cnetmod::http::http_version_preference::http2_only}};
        auto stream = cli.server_stream_messages({.service = "example.Stream", .method = "Ticks"})
            | cnetmod::take(2);
        while (auto item = co_await stream.next())
        {
            if (!*item)
            {
                stream_error = item->error().message;
                break;
            }
            if (!item->value().empty())
                received.push_back(static_cast<std::uint8_t>(item->value()[0]));
        }
        cli.close();
        http_server.stop();
        io->stop();
    };

    auto client_task = run_client();
    client_task.handle().resume();
    io->run();

    ASSERT_EQ(stream_error, std::string{});
    ASSERT_EQ(received.size(), std::size_t{2});
    ASSERT_EQ(received[0], std::uint8_t{11});
    ASSERT_EQ(received[1], std::uint8_t{22});
}

RUN_TESTS()
