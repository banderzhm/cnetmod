module;

#include <cnetmod/config.hpp>

module cnetmod.protocol.http.v3.session;

import std;
import cnetmod.core.buffer;
import cnetmod.core.error;
import cnetmod.core.log;
import cnetmod.coro.spawn;
import cnetmod.coro.task;
import cnetmod.coro.cancel;
import cnetmod.io.io_context;
import cnetmod.protocol.http.semantics;
import cnetmod.protocol.quic;
import cnetmod.protocol.http.v3.frame;
import cnetmod.protocol.http.v3.qpack;
import cnetmod.utils;

namespace cnetmod::http::v3 {

// MSVC does not make a non-exported using-declaration from the primary module
// interface visible to an implementation unit.  Keep these local aliases so
// this implementation has the same unambiguous QUIC spelling on every
// compiler.
using quic::quic_connection;
using quic::stream_id;


#include "http3_session_shared.inc"

http3_prepared_response::http3_prepared_response(int status,
    std::string headers, std::string complete) noexcept
    : status_(status), headers_(std::move(headers)), complete_(std::move(complete))
{
}

auto http3_prepared_response::encode(int status,
    std::span<const header_field> fields, std::string_view body)
    -> std::expected<http3_prepared_response, std::error_code>
{
    auto encoded_headers = qpack_static_response_headers::encode(status, fields);
    if (!encoded_headers)
        return std::unexpected(encoded_headers.error());
    auto encoded_header_frame =
        encode_http3_frame(headers_frame{encoded_headers->encoded()});
    auto complete = encoded_header_frame;
    if (!body.empty())
        append_http3_frame(complete,
            static_cast<std::uint64_t>(http3_frame_type::data),
            ::utils::conv::to_bytes(body));
    const auto as_string = [](const byte_buffer& bytes)
    {
        return std::string{
            reinterpret_cast<const char*>(bytes.data()), bytes.size()};
    };
    return http3_prepared_response{status,
        as_string(encoded_header_frame), as_string(complete)};
}

auto http3_prepared_response::status() const noexcept -> int
{
    return status_;
}

auto http3_prepared_response::payload(bool suppress_body) const noexcept
    -> std::string_view
{
    return suppress_body ? headers_ : complete_;
}

auto make_webtransport_connect_request(std::string host, std::string path)
    -> http3_request
{
    http3_request request;
    request.method = http_method::CONNECT;
    request.host = std::move(host);
    request.path = path.empty() ? "/" : std::move(path);
    request.protocol = "webtransport";
    request.headers.insert_or_assign("sec-webtransport-http3-draft02", "1");
    return request;
}


webtransport_session::webtransport_session(quic_connection& connection,
    stream_id session_id) noexcept
    : state_(std::make_shared<webtransport_session_state>(connection, session_id))
{
}

auto encode_webtransport_bidirectional_stream_preface(stream_id session_id)
    -> std::expected<std::vector<std::byte>, std::error_code>
{
    if (!is_webtransport_session_id(session_id))
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    const auto encoded = quic::encode_varint(session_id);
    if (!encoded)
        return std::unexpected(encoded.error());
    return std::vector<std::byte>(encoded->first.begin(),
        encoded->first.begin() + encoded->second);
}

auto encode_webtransport_unidirectional_stream_preface(stream_id session_id)
    -> std::expected<std::vector<std::byte>, std::error_code>
{
    if (!is_webtransport_session_id(session_id))
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    const auto type = quic::encode_varint(webtransport_unidirectional_stream_type);
    const auto session = quic::encode_varint(session_id);
    if (!type)
        return std::unexpected(type.error());
    if (!session)
        return std::unexpected(session.error());
    std::vector<std::byte> result;
    result.reserve(type->second + session->second);
    result.insert(result.end(), type->first.begin(), type->first.begin() + type->second);
    result.insert(result.end(), session->first.begin(), session->first.begin() + session->second);
    return result;
}

auto decode_webtransport_stream_preface(byte_view bytes, bool unidirectional)
    -> std::expected<std::pair<stream_id, std::size_t>, std::error_code>
{
    std::size_t used{};
    if (unidirectional)
    {
        const auto type = quic::decode_varint(bytes);
        if (!type)
            return std::unexpected(type.error());
        if (type->first != webtransport_unidirectional_stream_type)
            return std::unexpected(std::make_error_code(std::errc::protocol_error));
        used = type->second;
    }
    else
    {
        // aioquic currently emits the older 0x41 marker before the session
        // ID. The RFC 9220 form begins directly with a client bidi stream ID
        // (a multiple of four), so the two forms are unambiguous.
        const auto type = quic::decode_varint(bytes);
        if (!type)
            return std::unexpected(type.error());
        if (type->first == webtransport_legacy_bidirectional_stream_type)
            used = type->second;
    }
    const auto session = quic::decode_varint(bytes.subspan(used));
    if (!session)
        return std::unexpected(session.error());
    if (!is_webtransport_session_id(session->first))
        return std::unexpected(std::make_error_code(std::errc::protocol_error));
    return std::pair{static_cast<stream_id>(session->first), used + session->second};
}

auto webtransport_session::id() const noexcept -> stream_id
{
    return state_ ? state_->session_id : stream_id{};
}

auto webtransport_session::is_open() const noexcept -> bool
{
    return state_ && state_->connection != nullptr && !state_->closed.load(std::memory_order_acquire) &&
        !state_->connection->is_closed();
}

auto webtransport_session::send_datagram(byte_view payload)
    -> task<std::expected<void, std::error_code>>
{
    if (!is_open())
        co_return std::unexpected(std::make_error_code(std::errc::not_connected));
    const auto encoded = encode_http_datagram(
        {webtransport_datagram_context_id(state_->session_id), payload});
    co_return co_await state_->connection->async_send_datagram(encoded);
}

auto webtransport_session::open_bidirectional_stream()
    -> task<std::expected<stream_id, std::error_code>>
{
    if (!is_open())
        co_return std::unexpected(std::make_error_code(std::errc::not_connected));
    const auto stream = co_await state_->connection->async_open_stream(true);
    if (!stream)
        co_return std::unexpected(stream.error());
    const auto preface = encode_webtransport_bidirectional_stream_preface(state_->session_id);
    if (!preface)
        co_return std::unexpected(preface.error());
    const auto sent = co_await state_->connection->async_send(*stream, *preface, false);
    if (!sent)
    {
        (void)co_await state_->connection->async_cancel_stream(*stream);
        co_return std::unexpected(sent.error());
    }
    state_->owned_streams.insert(*stream);
    co_return *stream;
}

auto webtransport_session::open_unidirectional_stream()
    -> task<std::expected<stream_id, std::error_code>>
{
    if (!is_open())
        co_return std::unexpected(std::make_error_code(std::errc::not_connected));
    const auto stream = co_await state_->connection->async_open_stream(false);
    if (!stream)
        co_return std::unexpected(stream.error());
    const auto preface = encode_webtransport_unidirectional_stream_preface(state_->session_id);
    if (!preface)
        co_return std::unexpected(preface.error());
    const auto sent = co_await state_->connection->async_send(*stream, *preface, false);
    if (!sent)
    {
        (void)co_await state_->connection->async_cancel_stream(*stream);
        co_return std::unexpected(sent.error());
    }
    state_->owned_streams.insert(*stream);
    co_return *stream;
}

auto webtransport_session::send_stream(stream_id stream, byte_view payload, bool finish)
    -> task<std::expected<void, std::error_code>>
{
    if (!is_open())
        co_return std::unexpected(std::make_error_code(std::errc::not_connected));
    if (!state_->owned_streams.contains(stream))
        co_return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));
    co_return co_await state_->connection->async_send(stream, payload, finish);
}

auto webtransport_session::receive_stream(stream_id stream, mutable_buffer output)
    -> task<std::expected<std::size_t, std::error_code>>
{
    if (!is_open())
        co_return std::unexpected(std::make_error_code(std::errc::not_connected));
    if (!state_->owned_streams.contains(stream))
        co_return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));
    // QUIC delivers a child stream's preface and application bytes in
    // independent packets.  Do not expose that packet boundary as a failed
    // WebTransport read: wait until the stream becomes readable, then retry.
    // `async_wait_readable` checks readiness before sleeping, so this has no
    // lost-wakeup window when a packet arrives between the two operations.
    for (;;)
    {
        const auto received = co_await state_->connection->async_recv(stream, output);
        if (received || received.error() != std::make_error_code(std::errc::operation_would_block))
        {

            co_return received;
        }
        const auto ready = co_await state_->connection->async_wait_readable(stream);
        if (!ready)
            co_return std::unexpected(ready.error());
    }
}


auto webtransport_session::close(std::uint64_t application_error_code,
    std::string_view reason) -> task<std::expected<void, std::error_code>>
{
    if (!state_ || state_->closed.exchange(true, std::memory_order_acq_rel))
        co_return {};
    if (state_->connection == nullptr || state_->connection->is_closed())
        co_return std::unexpected(std::make_error_code(std::errc::not_connected));
    state_->streams.close();
    state_->datagrams.close();
    state_->closes.close();
    if (application_error_code == 0U && reason.empty())
    {
        const auto sent = co_await state_->connection->async_send(
            state_->session_id, std::span<const std::byte>{}, true);
        if (!sent)
            co_return std::unexpected(sent.error());
        co_return {};
    }
    const auto capsule = make_webtransport_close_capsule(application_error_code, reason);
    if (!capsule)
        co_return std::unexpected(capsule.error());
    const auto frame = encode_http3_frame(data_frame{
        byte_view{capsule->data(), capsule->size()}});
    const auto sent = co_await state_->connection->async_send(state_->session_id, frame, true);
    if (!sent)
        co_return std::unexpected(sent.error());
    co_return {};
}

auto webtransport_session::accept_stream()
    -> task<std::expected<stream_id, std::error_code>>
{
    if (!state_)
        co_return std::unexpected(std::make_error_code(std::errc::not_connected));
    auto stream = co_await state_->streams.receive();
    if (!stream)
        co_return std::unexpected(std::make_error_code(std::errc::not_connected));
    co_return *stream;
}

auto webtransport_session::receive_datagram()
    -> task<std::expected<std::vector<std::byte>, std::error_code>>
{
    if (!state_)
        co_return std::unexpected(std::make_error_code(std::errc::not_connected));
    auto payload = co_await state_->datagrams.receive();
    if (!payload)
        co_return std::unexpected(std::make_error_code(std::errc::not_connected));
    co_return std::move(*payload);
}

auto webtransport_session::wait_for_close()
    -> task<std::expected<webtransport_close_info, std::error_code>>
{
    if (!state_)
        co_return std::unexpected(std::make_error_code(std::errc::not_connected));
    auto close = co_await state_->closes.receive();
    if (!close)
        co_return std::unexpected(std::make_error_code(std::errc::not_connected));
    co_return std::move(*close);
}

http3_server_session::http3_server_session(quic_connection& connection, server_request_handler handler)
    : conn_(connection), handler_(std::move(handler)), encoder_(0), decoder_(0)
{
    local_settings_.enable_datagram = conn_.datagrams_configured();
    local_settings_.enable_connect_protocol = local_settings_.enable_datagram;
    local_settings_.enable_webtransport = false;
    local_settings_.webtransport_max_sessions = 0U;
}

http3_server_session::http3_server_session(quic_connection& connection,
    async_server_request_handler handler)
    : conn_(connection), async_handler_(std::move(handler)), encoder_(0), decoder_(0)
{
    local_settings_.enable_datagram = conn_.datagrams_configured();
    local_settings_.enable_connect_protocol = local_settings_.enable_datagram;
    local_settings_.enable_webtransport = false;
    local_settings_.webtransport_max_sessions = 0U;
}

http3_server_session::http3_server_session(quic_connection& connection,
    streaming_server_request_handler handler)
    : conn_(connection), streaming_handler_(std::move(handler)), encoder_(0), decoder_(0)
{
    local_settings_.enable_datagram = conn_.datagrams_configured();
    local_settings_.enable_connect_protocol = local_settings_.enable_datagram;
    local_settings_.enable_webtransport = false;
    local_settings_.webtransport_max_sessions = 0U;
}

auto http3_server_session::configure_request_body_stream(
    request_body_stream_options options) -> void
{
    if (options.max_bytes == 0 || options.chunk_capacity == 0)
        throw std::invalid_argument(
            "request body stream limits must be positive");
    request_body_options_ = options;
}

http3_server_session::http3_server_session(quic_connection& connection,
    async_webtransport_handler handler)
    : conn_(connection), webtransport_handler_(std::move(handler)), encoder_(0), decoder_(0)
{
    local_settings_.enable_datagram = conn_.datagrams_configured();
    local_settings_.enable_connect_protocol = local_settings_.enable_datagram;
    local_settings_.enable_webtransport = local_settings_.enable_datagram;
    local_settings_.webtransport_max_sessions = local_settings_.enable_webtransport ? 1U : 0U;
}

http3_server_session::http3_server_session(quic_connection& connection,
    http3_server_handlers handlers)
    : conn_(connection), async_handler_(std::move(handlers.request)), webtransport_handler_(std::move(handlers.webtransport)), encoder_(0), decoder_(0)
{
    local_settings_.enable_datagram = conn_.datagrams_configured();
    local_settings_.enable_connect_protocol = local_settings_.enable_datagram;
    local_settings_.enable_webtransport = local_settings_.enable_datagram &&
        static_cast<bool>(webtransport_handler_);
    local_settings_.webtransport_max_sessions = local_settings_.enable_webtransport ? 1U : 0U;
}

auto http3_server_session::completed_header_blocks(stream_id id)
    -> std::deque<std::vector<header_field>>&
{
    // Request parsing only reads and pops completed blocks, so an absent
    // entry can share one empty scratch deque.  QPACK-blocked blocks are
    // inserted by the decoder coroutine for that stream id alone.
    const auto it = completed_headers_.find(id);
    return it != completed_headers_.end() ? it->second : no_completed_headers_;
}

auto http3_server_session::configure_local_settings(http3_settings settings) noexcept -> void
{
    // Datagram and WebTransport settings are derived from the QUIC transport
    // configuration and handler kind; a listener-level QPACK setting must not
    // accidentally advertise an application feature the connection cannot
    // carry.  QPACK is the only part intentionally overridden here.
    local_settings_.max_header_list_size = settings.max_header_list_size;
    local_settings_.qpack_max_table_capacity = settings.qpack_max_table_capacity;
    local_settings_.qpack_blocked_streams = settings.qpack_blocked_streams;
    local_settings_.qpack_encoder_max_table_capacity =
        settings.qpack_encoder_max_table_capacity;
    decoder_.set_max_table_capacity(settings.qpack_max_table_capacity);
    decoder_.set_max_blocked_streams(settings.qpack_blocked_streams);
    encoder_.set_local_table_limit(settings.qpack_encoder_max_table_capacity);
}

auto http3_server_session::configure_push_cancellation_observer(
    server_push_cancellation_observer observer) -> void
{
    push_cancellation_observer_ = std::move(observer);
}

auto http3_server_session::run() -> task<void>
{

    if (!control_stream_sent_ && !closing_)
    {
        auto sent = co_await send_control_stream(conn_, local_settings_);
        if (sent)
        {
            control_stream_sent_ = true;
            control_stream_ = *sent;
        }
        else
        {
            co_await conn_.async_close(sent.error(), "HTTP/3 control stream setup failed");
            co_return;
        }
        auto qpack_streams = co_await initialize_qpack_streams(conn_, qpack_encoder_stream_, qpack_decoder_stream_);
        if (!qpack_streams)
        {
            co_await conn_.async_close(qpack_streams.error(), "HTTP/3 QPACK stream setup failed");
            co_return;
        }
    }
    while (!closing_ && !conn_.is_closed())
    {
        // Several streams usually arrive in one packet; take the queued ones
        // without a coroutine frame per accept.
        std::expected<stream_id, std::error_code> accepted{std::unexpect,
            std::make_error_code(std::errc::not_connected)};
        if (const auto queued = conn_.try_accept_stream())
            accepted = *queued;
        else
        {
            // End of an accept batch: one decoder-stream write carries the
            // acknowledgements its requests left pending; the response flush
            // already scheduled for the batch sends it with the responses.
            batching_decoder_acks_ = false;
            if (decoder_.has_pending_decoder_instructions() && !conn_.is_closed())
                (void)co_await flush_qpack_decoder_instructions(
                    conn_, decoder_, qpack_decoder_stream_);
            // Responses committed inline during the batch leave together,
            // acknowledgements included, in one flush.
            if (std::exchange(inline_writes_pending_, false))
                co_await conn_.flush_pending_writes();
            accepted = co_await conn_.async_accept_stream();
        }
        if (!accepted)
            break;

        // serve_peer_stream counts the stream in stream_tasks_.
        // Keep each peer-stream coroutine owned by the I/O context instead of
        // an unowned eager detached frame.  A session can accept another
        // connection's stream while an earlier stream is suspended; ownership
        // through spawn() prevents that re-entrant interleaving from dropping
        // the later coroutine before its first receive awaiter is installed.
        // stream_tasks_ keeps this session alive until every spawned child
        // invokes its scope guard.  The accept loop already runs on the
        // connection's context, so start the child inline instead of paying
        // a post-queue allocation and reactor hop for every request stream.
        batching_decoder_acks_ = true;
        serve_peer_stream(*accepted);
    }
    batching_decoder_acks_ = false;
    if (std::exchange(inline_writes_pending_, false))
        co_await conn_.flush_pending_writes();
    close_qpack_waiters(qpack_waiters_);
    co_await stream_tasks_.wait();
}

auto http3_server_session::cancel_request(stream_id id) -> task<void>
{
    (void)co_await conn_.async_cancel_stream(id);
}

void http3_server_session::finish_peer_stream(stream_id id, bool unidirectional) noexcept
{
    // operator[] during header decoding also inserts an empty queue
    // for unblocked requests. Release it on every exit, including
    // cancellation/error paths, rather than retaining one per request.
    if (!completed_headers_.empty())
        completed_headers_.erase(id);
    if (!qpack_waiters_.empty())
    {
        if (qpack_waiters_.contains(id))
            (void)decoder_.cancel_blocked_stream(id);
        qpack_waiters_.erase(id);
    }
    (void)conn_.retire_stream(id);
    if (unidirectional)
    {
        peer_unidirectional_stream_types_.erase(id);
        peer_unidirectional_stream_bytes_.erase(id);
    }
    if (!unidirectional)
    {
        --active_streams_;
        if (received_goaway_ && active_streams_ == 0U && !closing_)
        {
            closing_ = true;
            spawn(conn_.context(),
                conn_.async_close({}, "peer completed HTTP/3 shutdown"));
        }
    }
    stream_tasks_.done();
}

auto http3_server_session::service_peer_stream(stream_id id,
    std::optional<resumed_stream> resumed) -> task<void>
{
    dynamic_buffer wire = resumed ? std::move(resumed->wire)
                                  : dynamic_buffer{webtransport_handler_ ? stream_read_chunk_size : initial_request_read_size};
    // The inline path already reached FIN: the whole request is in `wire`.
    const bool received_fin = resumed && resumed->fin;
    std::shared_ptr<channel<std::monostate>> resumed_qpack_waiter =
        resumed ? std::move(resumed->qpack_waiter) : nullptr;
    // Explicit streaming handlers can start once the request HEADERS frame is
    // complete. Keep the remaining DATA/trailer frames in `wire` for the
    // concurrent body pump below; synchronous and legacy async handlers retain
    // the complete-body path.
    std::optional<http3_request> streaming_request;
    const bool unidirectional = (id & 0x02U) != 0U;
    // A child stream can be accepted before the coroutine servicing its
    // CONNECT stream has registered the WebTransport session.  Therefore the
    // decision cannot depend on the *current* session map: with a
    // WebTransport handler every bidirectional stream must first have its
    // preface classified (and may need to wait for more preface bytes).
    // Otherwise a fragmented 0x41 + session-id legacy preface is permanently
    // mistaken for an HTTP/3 request frame by this coroutine.  This applies
    // to unidirectional children as well: their WebTransport stream type is
    // distinct from HTTP/3's control/QPACK stream types, so non-matches fall
    // through to the normal HTTP/3 validation below.
    bool stream_classified = !webtransport_handler_;
    if (!unidirectional)
        ++active_streams_;
    scope_guard completion{[this, id, unidirectional]
        {
            finish_peer_stream(id, unidirectional);
        }};
    // Filled by the WebTransport classifier when the stream is instead an
    // ordinary HTTP request. It must outlive the initial receive loop so the
    // normal request path can reuse the single QPACK decode below.
    std::optional<http3_request> pre_parsed_request;

    while (!received_fin)
    {

        // Most request HEADERS fit in the first small allocation. Reuse its
        // unwritten tail when checking FIN instead of growing by a full 2 KiB
        // before learning that no bytes remain. Larger/fragmented requests
        // retain the normal read chunk and complete-body validation below.
        const auto read_size = !webtransport_handler_ && wire.readable_bytes() < initial_request_read_size
            ? initial_request_read_size - wire.readable_bytes()
            : stream_read_chunk_size;
        const auto destination = wire.prepare(stream_classified ? read_size : 1U);
        // Request bytes are normally already buffered when this stream is
        // serviced; read them inline and only fall back to the coroutine path
        // when the connection state is busy or the read must grant credit.
        auto immediate = conn_.try_recv(id, destination);
        auto received = immediate ? std::move(*immediate)
                                  : co_await conn_.async_recv(id, destination);
        if (!received)
        {

            if (received.error() != std::make_error_code(std::errc::operation_would_block))
            {
                if (unidirectional)
                    co_await finish_peer_unidirectional_stream(id);
                co_return;
            }
            auto ready = co_await conn_.async_wait_readable(id);
            if (!ready)
                co_return;
            continue;
        }
        if (*received == 0U)
        {
            if (unidirectional)
            {
                co_await finish_peer_unidirectional_stream(id);
                co_return;
            }
            if (conn_.is_stream_cancelled(id))
            {
                (void)co_await conn_.async_cancel_stream(id);
                co_return;
            }
            break;
        }

        wire.commit(*received);
        const auto header_allowance = local_settings_.max_header_list_size == 0U
            ? 65536U
            : local_settings_.max_header_list_size;
        const auto maximum_wire = request_body_options_.max_bytes >
                std::numeric_limits<std::uint64_t>::max() - header_allowance
            ? std::numeric_limits<std::uint64_t>::max()
            : request_body_options_.max_bytes + header_allowance;
        if (!unidirectional && wire.readable_bytes() > maximum_wire)
        {
            (void)co_await conn_.async_cancel_stream(id, 0x107U);
            co_return;
        }

        if (!stream_classified)
        {
            const auto routed = route_webtransport_stream(
                id, wire.readable_view(), unidirectional);
            if (!routed)
            {
                if (routed.error() == std::make_error_code(std::errc::message_size))
                    continue;
                if (routed.error() ==
                    std::make_error_code(std::errc::resource_unavailable_try_again))
                {
                    // The peer opened a valid WebTransport child stream before
                    // the CONNECT handler published its session.  Wait for
                    // that one-shot publication without consuming or
                    // reclassifying the already buffered preface.
                    pending_webtransport_streams_.fetch_add(1U,
                        std::memory_order_acq_rel);
                    const auto retry = route_webtransport_stream(
                        id, wire.readable_view(), unidirectional);
                    if (retry && *retry)
                    {
                        pending_webtransport_streams_.fetch_sub(1U,
                            std::memory_order_acq_rel);
                        co_return;
                    }
                    if (!retry && retry.error() != std::make_error_code(std::errc::resource_unavailable_try_again))
                    {
                        pending_webtransport_streams_.fetch_sub(1U,
                            std::memory_order_acq_rel);
                        co_await conn_.async_close(retry.error(),
                            "invalid WebTransport stream preface");
                        co_return;
                    }
                    (void)co_await webtransport_registration_.receive();
                    pending_webtransport_streams_.fetch_sub(1U,
                        std::memory_order_acq_rel);
                    continue;
                }
                co_await conn_.async_close(routed.error(),
                    "invalid WebTransport stream preface");
                co_return;
            }
            if (*routed)
                co_return;
            stream_classified = true;
        }

        if (unidirectional)
        {
            auto validated = co_await process_peer_unidirectional_stream(
                id, wire.readable_view());
            if (validated)
            {
                wire.consume(take_peer_unidirectional_consumed_bytes(id));
                if (wire.readable_bytes() > 65536U)
                {
                    co_await conn_.async_close(std::make_error_code(std::errc::message_size),
                        "HTTP/3 incomplete control frame exceeds buffer limit");
                    co_return;
                }
                if (received_goaway_ && active_streams_ == 0U)
                {
                    co_await conn_.async_close({}, "peer completed HTTP/3 shutdown");
                    co_return;
                }
                continue;
            }
            if (validated.error() == std::make_error_code(std::errc::message_size) &&
                wire.readable_bytes() <= 65536U)
                continue;
            co_await conn_.async_close(validated.error(), "invalid HTTP/3 unidirectional stream");
            co_return;
        }

        if (streaming_handler_ && !streaming_request)
        {
            // A request stream must begin with one complete HEADERS frame.
            // DATA may already have arrived in the same UDP delivery, so only
            // consume the header frame here and leave the rest for the body
            // pump. QPACK-blocked headers are retried as decoder instructions
            // arrive on the peer encoder stream.
            auto first = decode_http3_frame(wire.readable_view());
            if (first && std::holds_alternative<headers_frame>(first->first))
            {
                std::expected<http3_request, std::error_code> parsed;
                std::shared_ptr<channel<std::monostate>> qpack_waiter;
                for (;;)
                {
                    {
                        co_await request_header_mutex_.lock();
                        cnetmod::async_lock_guard header_guard{
                            request_header_mutex_, std::adopt_lock};
                        parsed = request_from_frames(
                            decoder_, wire.readable_view().first(first->second), id,
                            completed_header_blocks(id));
                        if (parsed)
                        {
                            std::expected<void, std::error_code> decoder_flush{};
                            if (decoder_.has_pending_decoder_instructions())
                                decoder_flush = co_await flush_qpack_decoder_instructions(
                                    conn_, decoder_, qpack_decoder_stream_);
                            if (!decoder_flush)
                                parsed = std::unexpected(decoder_flush.error());
                        }
                        if (!parsed && parsed.error() == std::make_error_code(std::errc::resource_unavailable_try_again))
                            qpack_waiter = qpack_waiter_for(qpack_waiters_, id);
                        else
                            qpack_waiters_.erase(id);
                    }
                    if (parsed)
                        break;
                    if (parsed.error() != std::make_error_code(std::errc::resource_unavailable_try_again))
                    {
                        co_await conn_.async_close(parsed.error(),
                            "invalid HTTP/3 request headers");
                        co_return;
                    }
                    // The block is retained by QPACK.  Do not read the body
                    // stream while it is blocked: a later DATA frame cannot
                    // make HEADERS decodable, and retrying it as one combined
                    // buffer turns a valid request into a protocol error.
                    const auto progress = co_await wait_for_peer_qpack_progress(conn_, decoder_, qpack_decoder_stream_, id, qpack_waiter);
                    if (!progress)
                    {
                        (void)co_await conn_.async_cancel_stream(id);
                        co_return;
                    }
                }
                parsed->body_stream = std::make_shared<request_body_stream>(
                    request_body_options_.chunk_capacity,
                    request_body_options_.max_bytes);
                streaming_request = std::move(*parsed);
                wire.consume(first->second);
                break;
            }
        }

        // Extended CONNECT stays writable for the lifetime of a WebTransport
        // session. Its request is therefore complete at HEADERS, rather than at
        // FIN as it is for ordinary HTTP requests. A listener that supports
        // WebTransport must inspect a request before it knows whether it is an
        // Extended CONNECT. Keep a successful ordinary-request parse and reuse it
        // below: parsing the same HEADERS twice mutates QPACK decoder state twice
        // (including duplicate Header Acknowledgements), which can stall an
        // otherwise ordinary response.
        if (webtransport_handler_)
        {
            std::expected<http3_request, std::error_code> parsed_request;
            {
                co_await request_header_mutex_.lock();
                cnetmod::async_lock_guard header_guard{
                    request_header_mutex_, std::adopt_lock};
                parsed_request = request_from_frames(decoder_, wire.readable_view(), id,
                    completed_header_blocks(id));
                if (parsed_request)
                {
                    std::expected<void, std::error_code> decoder_flush{};
                    if (decoder_.has_pending_decoder_instructions())
                        decoder_flush = co_await flush_qpack_decoder_instructions(
                            conn_, decoder_, qpack_decoder_stream_);
                    if (!decoder_flush)
                        parsed_request = std::unexpected(decoder_flush.error());
                }
            }

            if (parsed_request && parsed_request->method == http_method::CONNECT &&
                parsed_request->protocol == "webtransport" && parsed_request->body.empty() &&
                parsed_request->trailers.empty())
            {
                if (!local_settings_.enable_datagram)
                {
                    (void)co_await conn_.async_cancel_stream(id, 0U);
                    co_return;
                }

                http3_response accepted;
                // Chromium still performs the WebTransport HTTP/3 draft
                // negotiation.  A successful Extended CONNECT must echo the
                // request's version marker so the browser can distinguish a
                // WebTransport-capable 200 response from a generic CONNECT
                // tunnel response.
                if (const auto version = parsed_request->headers.find(
                        "sec-webtransport-http3-draft02");
                    version != parsed_request->headers.end())
                    accepted.headers.emplace(version->first, version->second);
                // Publish the session before exposing the successful CONNECT
                // response.  A peer is allowed to create a child stream as
                // soon as it receives 2xx; registering afterwards races the
                // child-stream classifier and can consume application bytes
                // while it still looks for a session owner.
                webtransport_session session{conn_, id};
                webtransport_sessions_.insert_or_assign(id, session.state());
                const auto pending = pending_webtransport_streams_.load(
                    std::memory_order_acquire);
                for (std::size_t index = 0; index < pending; ++index)
                    (void)webtransport_registration_.try_send({});
                {
                    co_await response_header_mutex_.lock();
                    cnetmod::async_lock_guard header_guard{
                        response_header_mutex_, std::adopt_lock};
                    auto encoded = response_frames(encoder_, accepted, id);
                    if (!encoded)
                    {
                        webtransport_sessions_.erase(id);
                        co_await conn_.async_close(encoded.error(),
                            "HTTP/3 WebTransport response encoding failed");
                        co_return;
                    }
                    auto encoder_flush = co_await flush_qpack_encoder_instructions(
                        conn_, encoder_, qpack_encoder_stream_);
                    if (!encoder_flush)
                    {
                        webtransport_sessions_.erase(id);
                        co_await conn_.async_close(encoder_flush.error(),
                            "HTTP/3 QPACK encoder stream failed");
                        co_return;
                    }
                    if (!(co_await conn_.async_send(id, *encoded, false)))
                    {
                        webtransport_sessions_.erase(id);
                        co_return;
                    }
                }

                spawn(conn_.context(), consume_webtransport_close_capsules(conn_, session.state()));
                start_datagram_dispatcher();
                cancel_token request_token;
                conn_.register_stream_cancellation(id, request_token);
                scope_guard unregister{[this, id]
                    {
                        conn_.unregister_stream_cancellation(id);
                    }};
                auto handled = co_await webtransport_handler_(*parsed_request, session, request_token);
                if (!handled && !request_token.is_cancelled())
                    (void)co_await conn_.async_cancel_stream(id, 0U);
                else if (session.is_open())
                    (void)co_await session.close();
                webtransport_sessions_.erase(id);

                co_return;
            }
            if (parsed_request)
                pre_parsed_request = std::move(*parsed_request);
        }
    }

    if (unidirectional)
        co_return;

    std::optional<http3_request> request;
    if (streaming_request)
    {
        request = std::move(streaming_request);
    }
    else if (pre_parsed_request)
    {
        request = std::move(pre_parsed_request);
    }
    else
    {
        std::shared_ptr<channel<std::monostate>> qpack_waiter;
        if (resumed_qpack_waiter)
        {
            // The inline parse found the HEADERS blocked and registered this
            // waiter; wait for the encoder stream before decoding again.
            qpack_waiter = std::move(resumed_qpack_waiter);
            const auto progress = co_await wait_for_peer_qpack_progress(
                conn_, decoder_, qpack_decoder_stream_, id, qpack_waiter);
            if (!progress)
            {
                (void)co_await conn_.async_cancel_stream(id);
                co_return;
            }
        }
        for (;;)
        {
            std::expected<http3_request, std::error_code> parsed_request;
            {
                co_await request_header_mutex_.lock();
                cnetmod::async_lock_guard header_guard{
                    request_header_mutex_, std::adopt_lock};
                parsed_request = request_from_frames(decoder_, wire.readable_view(), id,
                    completed_header_blocks(id));
                if (parsed_request)
                {
                    std::expected<void, std::error_code> decoder_flush{};
                    // Within an accept batch with other requests in flight,
                    // run() commits this acknowledgement with the batch's.
                    if (decoder_.has_pending_decoder_instructions() &&
                        !(batching_decoder_acks_ && active_streams_ > 1U))
                        decoder_flush = co_await flush_qpack_decoder_instructions(
                            conn_, decoder_, qpack_decoder_stream_);
                    if (!decoder_flush)
                        parsed_request = std::unexpected(decoder_flush.error());
                }
                if (!parsed_request && parsed_request.error() == std::make_error_code(std::errc::resource_unavailable_try_again))
                    qpack_waiter = qpack_waiter_for(qpack_waiters_, id);
                else
                    qpack_waiters_.erase(id);
            }
            if (parsed_request)
            {
                request = std::move(*parsed_request);
                break;
            }
            if (parsed_request.error() != std::make_error_code(std::errc::resource_unavailable_try_again))
            {
                co_await conn_.async_close(parsed_request.error(),
                    "invalid HTTP/3 request stream");
                co_return;
            }
            const auto progress = co_await wait_for_peer_qpack_progress(conn_, decoder_, qpack_decoder_stream_, id, qpack_waiter);
            if (!progress)
            {
                (void)co_await conn_.async_cancel_stream(id);
                co_return;
            }
        }
    }

    if (request->body.size() > request_body_options_.max_bytes)
    {
        (void)co_await conn_.async_cancel_stream(id, 0x107U);
        co_return;
    }
    http3_response response;
    if (request->body_stream)
    {
        // The handler and the body pump run concurrently. A bounded channel
        // supplies real back-pressure: once the handler stops consuming, the
        // QUIC receive loop stops reading and stream flow control takes over.
        auto body_stream = request->body_stream;
        cancel_token request_token;
        cancel_token pump_token;
        conn_.register_stream_cancellation(id, request_token);
        scope_guard unregister{[this, id]
            {
                conn_.unregister_stream_cancellation(id);
            }};
        scope_guard close_body{[body_stream]
            {
                body_stream->close();
            }};

        auto consume_body = [&]() -> task<std::expected<void, std::error_code>>
        {
            bool complete{};
            // Wake a handler waiting for the terminal nullopt once the peer
            // FIN (or any body-pump error/cancellation) ends this coroutine.
            scope_guard body_done{[&]
                {
                    body_stream->close();
                    if (!complete && !pump_token.is_cancelled())
                        request_token.cancel();
                }};
            bool trailers_seen = false;
            std::shared_ptr<channel<std::monostate>> qpack_waiter;
            auto process_available = [&]()
                -> task<std::expected<void, std::error_code>>
            {
                while (wire.readable_bytes() != 0U)
                {
                    auto decoded = decode_http3_frame(wire.readable_view());
                    if (!decoded)
                    {
                        if (decoded.error() ==
                            std::make_error_code(std::errc::message_size))
                            co_return {};
                        co_return std::unexpected(decoded.error());
                    }
                    if (const auto* data = std::get_if<data_frame>(&decoded->first))
                    {
                        if (trailers_seen)
                            co_return std::unexpected(
                                std::make_error_code(std::errc::protocol_error));
                        request_body_chunk chunk{data->data.begin(), data->data.end()};
                        wire.consume(decoded->second);
                        if (!(co_await body_stream->send(std::move(chunk))))
                            co_return std::unexpected(
                                std::make_error_code(std::errc::operation_canceled));
                    }
                    else if (const auto* headers =
                                 std::get_if<headers_frame>(&decoded->first))
                    {
                        if (trailers_seen)
                            co_return std::unexpected(
                                std::make_error_code(std::errc::protocol_error));
                        std::expected<std::vector<header_field>, std::error_code> fields;
                        {
                            co_await request_header_mutex_.lock();
                            cnetmod::async_lock_guard header_guard{
                                request_header_mutex_, std::adopt_lock};
                            auto& completed_headers = completed_header_blocks(id);
                            if (!completed_headers.empty())
                            {
                                fields = std::move(completed_headers.front());
                                completed_headers.pop_front();
                            }
                            else
                                fields = decoder_.decode(headers->encoded_headers, id);
                            if (fields)
                            {
                                std::expected<void, std::error_code> decoder_flush{};
                                if (decoder_.has_pending_decoder_instructions())
                                    decoder_flush = co_await flush_qpack_decoder_instructions(
                                        conn_, decoder_, qpack_decoder_stream_);
                                if (!decoder_flush)
                                    fields = std::unexpected(decoder_flush.error());
                            }
                            if (!fields && fields.error() == std::make_error_code(std::errc::resource_unavailable_try_again))
                                qpack_waiter = qpack_waiter_for(qpack_waiters_, id);
                            else
                                qpack_waiters_.erase(id);
                        }
                        if (!fields)
                            co_return std::unexpected(fields.error());
                        wire.consume(decoded->second);
                        for (const auto& field : *fields)
                        {
                            if (field.name.starts_with(':'))
                                co_return std::unexpected(
                                    std::make_error_code(std::errc::protocol_error));
                            request->trailers.insert_or_assign(field.name, field.value);
                        }
                        trailers_seen = true;
                    }
                    else
                    {
                        co_return std::unexpected(
                            std::make_error_code(std::errc::protocol_error));
                    }
                }
                co_return {};
            };

            for (;;)
            {
                if (pump_token.is_cancelled())
                    co_return {};
                auto processed = co_await process_available();
                if (!processed)
                {
                    if (pump_token.is_cancelled())
                        co_return {};
                    if (processed.error() == std::make_error_code(std::errc::resource_unavailable_try_again))
                    {
                        // The trailer HEADERS frame remains at the front of
                        // `wire`; wait for its QPACK inserts instead of
                        // consuming it and misclassifying a later DATA frame.
                        const auto progress = co_await wait_for_peer_qpack_progress(conn_, decoder_, qpack_decoder_stream_, id, qpack_waiter, &pump_token);
                        if (progress)
                            continue;
                        if (pump_token.is_cancelled())
                            co_return {};
                        request_token.cancel();
                        co_return std::unexpected(
                            std::make_error_code(std::errc::not_connected));
                    }
                    request_token.cancel();
                    co_return std::unexpected(processed.error());
                }
                auto received = co_await conn_.async_recv(
                    id, wire.prepare(stream_read_chunk_size));
                if (!received)
                {
                    if (received.error() ==
                        std::make_error_code(std::errc::operation_would_block))
                    {
                        auto ready = co_await conn_.async_wait_readable(
                            id, pump_token);
                        if (!ready)
                        {
                            if (pump_token.is_cancelled())
                                co_return {};
                            co_return std::unexpected(ready.error());
                        }
                        continue;
                    }
                    co_return std::unexpected(received.error());
                }
                if (*received == 0U)
                    break;
                wire.commit(*received);
            }
            auto processed = co_await process_available();
            if (pump_token.is_cancelled())
                co_return {};
            if (!processed)
                co_return std::unexpected(processed.error());
            complete = true;
            co_return {};
        };

        auto invoke_handler = [&]()
            -> task<std::expected<void, std::error_code>>
        {
            auto handled = co_await streaming_handler_(*request, response,
                *body_stream, request_token);
            // A handler that deliberately returns before draining the body
            // must not leave the receive coroutine parked forever.
            pump_token.cancel();
            body_stream->close();
            co_return handled;
        };

        auto [handled, body_result] = co_await when_all(
            invoke_handler(), consume_body());

        // invoke_handler cancels only its independent pump token
        // after a normal early return. Only a peer/connection cancellation
        // terminates the response; local pump shutdown preserves it.
        if (conn_.is_stream_cancelled(id))
        {
            co_await cancel_request(id);
            co_return;
        }
        if (!handled || !body_result)
        {
            if (body_stream->error() ==
                std::make_error_code(std::errc::message_size))
                response.status = status::payload_too_large;
            else if (!request_token.is_cancelled())
                response.status = status::internal_server_error;
            response.body.clear();
            response.shared_body.reset();
            response.static_headers.reset();
            response.prepared = nullptr;
        }
    }
    else if (async_handler_)
    {

        cancel_token request_token;
        conn_.register_stream_cancellation(id, request_token);
        scope_guard unregister{[this, id]
            {
                conn_.unregister_stream_cancellation(id);
            }};
        auto handled = co_await async_handler_(*request, response, request_token);

        if (!handled)
        {
            if (request_token.is_cancelled())
            {
                co_await cancel_request(id);
                co_return;
            }
            response.status = status::internal_server_error;
            response.body.clear();
            response.shared_body.reset();
            response.static_headers.reset();
            response.prepared = nullptr;
        }
    }
    else if (handler_(*request, response))
    {
        response.status = status::internal_server_error;
        response.body.clear();
        response.shared_body.reset();
        response.prepared_shared_wire.reset();
        response.static_headers.reset();
        response.prepared = nullptr;
    }
    co_await send_response(id, request->method, response);
}

auto http3_server_session::send_response(stream_id id, http_method method,
    http3_response& response) -> task<void>
{
    // PUSH_PROMISE frames are part of the parent request stream and must
    // precede its final response HEADERS. Do this only after the handler has
    // produced its complete response so an invalid push never escapes as a
    // half-promise.
    const auto pushed = co_await send_pushes(id, response.pushes);
    if (!pushed)
    {
        if (pushed.error() == std::make_error_code(std::errc::operation_not_permitted))
        {
            // Server push is optional. A client that did not advertise a
            // limit receives the primary response unchanged.
            response.pushes.clear();
        }
        else
        {
            (void)co_await conn_.async_cancel_stream(id);
            co_return;
        }
    }

    // RFC 9114 carries HEAD responses on the same stream shape as any other
    // response, but a HEAD response never contains DATA. Keep headers (and an
    // explicitly supplied Content-Length) while suppressing either body form.
    const bool suppress_response_body = response_forbids_content(
        response.status, method == http_method::HEAD);
    if (suppress_response_body)
        response.body_source.reset();

    if (response.prepared)
    {
        if (!valid_prepared_response(response))
        {
            (void)co_await conn_.async_cancel_stream(id);
            co_return;
        }
        auto encoded = copy_prepared_response(
            *response.prepared, suppress_response_body);
        const auto sent = co_await conn_.async_send(id, std::move(encoded), true);
        if (!sent)
            co_await cancel_request(id);
        co_return;
    }

    if (response.prepared_shared_wire && !suppress_response_body &&
        response.pushes.empty() && response.trailers.empty() &&
        response.headers.empty() && !response.body_source)
    {
        const auto sent = co_await conn_.async_send_shared(
            id, {}, response.prepared_shared_wire, true);
        if (!sent)
            co_await cancel_request(id);
        co_return;
    }

    const auto declared_length = response_declared_length(response);
    if (!declared_length)
    {
        (void)co_await conn_.async_cancel_stream(id);
        co_return;
    }
    const auto buffered_body = buffered_response_body(response);
    if (!buffered_body || (response.body_source && response.shared_body))
    {
        (void)co_await conn_.async_cancel_stream(id);
        co_return;
    }
    if (!suppress_response_body && !response.body_source && declared_length &&
        *declared_length && **declared_length != buffered_body->size())
    {
        (void)co_await conn_.async_cancel_stream(id);
        co_return;
    }

    if (response.body_source)
    {
        if (!response.body.empty() || response.shared_body)
        {
            (void)co_await conn_.async_cancel_stream(id);
            co_return;
        }

        cancel_token response_token;
        conn_.register_stream_cancellation(id, response_token);
        scope_guard response_unregister{[this, id]
            {
                conn_.unregister_stream_cancellation(id);
            }};
        const auto source = response.body_source;
        auto expected_length = source->content_length();
        if (!expected_length && declared_length)
            expected_length = *declared_length;
        if (expected_length && declared_length && *declared_length &&
            *expected_length != **declared_length)
        {
            (void)co_await conn_.async_cancel_stream(id);
            co_return;
        }
        std::uint64_t sent_length = 0U;

        auto cancel_response = [&]() -> task<void>
        {
            (void)co_await conn_.async_cancel_stream(id);
        };

        std::expected<void, std::error_code> response_sent;
        {
            co_await response_header_mutex_.lock();
            cnetmod::async_lock_guard header_guard{
                response_header_mutex_, std::adopt_lock};
            auto encoded = response_headers_frame(encoder_, response, id);
            if (!encoded)
            {
                co_await conn_.async_close(encoded.error(),
                    "HTTP/3 streaming response header encoding failed");
                co_return;
            }
            auto encoder_flush = co_await flush_qpack_encoder_instructions(
                conn_, encoder_, qpack_encoder_stream_);
            if (!encoder_flush)
            {
                co_await conn_.async_close(encoder_flush.error(),
                    "HTTP/3 QPACK encoder stream failed");
                co_return;
            }
            response_sent = co_await conn_.async_send(id, std::move(*encoded), false);
        }
        if (!response_sent)
        {
            co_await cancel_request(id);
            co_return;
        }

        for (;;)
        {
            if (response_token.is_cancelled())
            {
                co_await cancel_response();
                co_return;
            }
            auto next = co_await source->next(response_token);
            if (!next)
            {
                if (response_token.is_cancelled())
                {
                    co_await cancel_response();
                    co_return;
                }
                break;
            }
            const auto chunk = next->view();
            if (chunk.empty())
                continue;
            if (expected_length &&
                (sent_length > *expected_length ||
                    chunk.size() > *expected_length - sent_length))
            {
                co_await cancel_response();
                co_return;
            }
            auto encoded = encode_http3_frame(data_frame{chunk});
            response_sent = co_await conn_.async_send(id, std::move(encoded), false);
            if (!response_sent)
                co_return;
            sent_length += chunk.size();
        }
        if (expected_length && sent_length != *expected_length)
        {
            co_await cancel_response();
            co_return;
        }

        if (!response.trailers.empty())
        {
            co_await response_header_mutex_.lock();
            cnetmod::async_lock_guard header_guard{
                response_header_mutex_, std::adopt_lock};
            auto encoded = response_trailers_frame(encoder_, response, id);
            if (!encoded)
            {
                co_await cancel_response();
                co_return;
            }
            auto encoder_flush = co_await flush_qpack_encoder_instructions(
                conn_, encoder_, qpack_encoder_stream_);
            if (!encoder_flush)
            {
                co_await cancel_response();
                co_return;
            }
            response_sent = co_await conn_.async_send(id, std::move(*encoded), true);
        }
        else
        {
            response_sent = co_await conn_.async_send(id, std::span<const std::byte>{}, true);
        }
        if (!response_sent)
        {
            co_await cancel_request(id);
            co_return;
        }

        co_return;
    }

    std::expected<void, std::error_code> response_sent;
    std::optional<byte_buffer> prepared_response;
    std::shared_ptr<const std::string> prepared_shared_body;
    {
        co_await response_header_mutex_.lock();
        cnetmod::async_lock_guard header_guard{
            response_header_mutex_, std::adopt_lock};
        auto encoded = response.shared_body && !suppress_response_body &&
                response.trailers.empty()
            ? response_headers_frame(encoder_, response, id)
            : response_frames(encoder_, response, id, suppress_response_body);
        if (!encoded)
        {
            co_await conn_.async_close(encoded.error(),
                "HTTP/3 response encoding failed");
            co_return;
        }

        // Publish encoder instructions before exposing the referring HEADERS,
        // but release encoder state before sending the response body. A large
        // response can wait for flow credit while peer decoder instructions
        // need this same mutex. QPACK retains referenced entries until ACK.
        auto instructions = encoder_.take_encoder_instructions();
        if (!instructions.empty())
        {
            if (!qpack_encoder_stream_)
            {
                co_await conn_.async_close(std::make_error_code(std::errc::protocol_error),
                    "HTTP/3 QPACK encoder stream unavailable");
                co_return;
            }
            const auto encoder_sent = co_await conn_.async_send(
                *qpack_encoder_stream_, std::move(instructions), false);
            if (!encoder_sent)
            {
                co_await conn_.async_close(encoder_sent.error(),
                    "HTTP/3 QPACK encoder stream failed");
                co_return;
            }
        }
        if (response.shared_body && !suppress_response_body &&
            response.trailers.empty())
        {
            append_varint(static_cast<std::uint64_t>(http3_frame_type::data), *encoded);
            append_varint(static_cast<std::uint64_t>(response.shared_body->size()), *encoded);
            prepared_shared_body = response.shared_body;
        }
        prepared_response.emplace(std::move(*encoded));
    }
    if (prepared_response)
    {
        if (prepared_shared_body)
        {
            std::vector<std::byte> prefix(
                std::make_move_iterator(prepared_response->begin()),
                std::make_move_iterator(prepared_response->end()));
            response_sent = co_await conn_.async_send_shared(id,
                std::move(prefix), std::move(prepared_shared_body), true);
        }
        else
        {
            response_sent = co_await conn_.async_send(
                id, prepared_response->release(), true);
        }
    }
    if (!response_sent)
        co_await cancel_request(id);
}

auto http3_server_session::respond_owned(stream_id id, http_method method,
    http3_response response) -> task<void>
{
    scope_guard completion{[this, id]
        {
            finish_peer_stream(id, false);
        }};
    co_await send_response(id, method, response);
}

auto http3_server_session::send_encoded_owned(stream_id id, byte_buffer instructions,
    std::vector<std::byte> encoded, std::shared_ptr<const std::string> shared_body)
    -> task<void>
{
    // Entered with response_header_mutex_ held when `instructions` is not
    // empty: encoder instructions must reach the encoder stream in the order
    // the HEADERS that refer to them were encoded.
    scope_guard completion{[this, id]
        {
            finish_peer_stream(id, false);
        }};
    if (!instructions.empty())
    {
        async_lock_guard header_guard{response_header_mutex_, std::adopt_lock};
        if (!qpack_encoder_stream_)
        {
            co_await conn_.async_close(std::make_error_code(std::errc::protocol_error),
                "HTTP/3 QPACK encoder stream unavailable");
            co_return;
        }
        const auto encoder_sent = co_await conn_.async_send(
            *qpack_encoder_stream_, instructions.release(), false);
        if (!encoder_sent)
        {
            co_await conn_.async_close(encoder_sent.error(),
                "HTTP/3 QPACK encoder stream failed");
            co_return;
        }
    }
    const auto sent = shared_body
        ? co_await conn_.async_send_shared(id, std::move(encoded), std::move(shared_body), true)
        : co_await conn_.async_send(id, std::move(encoded), true);
    if (!sent)
        co_await cancel_request(id);
}

auto http3_server_session::close_owned(stream_id id, std::error_code error) -> task<void>
{
    scope_guard completion{[this, id]
        {
            finish_peer_stream(id, false);
        }};
    co_await conn_.async_close(error, "invalid HTTP/3 request stream");
}

auto http3_server_session::cancel_owned(stream_id id, std::uint64_t code) -> task<void>
{
    scope_guard completion{[this, id]
        {
            finish_peer_stream(id, false);
        }};
    (void)co_await conn_.async_cancel_stream(id, code);
}

void http3_server_session::serve_peer_stream(stream_id id)
{
    stream_tasks_.add();
    const bool unidirectional = (id & 0x02U) != 0U;
    // Only complete requests for a synchronous handler are served here; every
    // other stream kind keeps its coroutine.
    if (unidirectional || webtransport_handler_ || streaming_handler_ || async_handler_ ||
        !handler_)
    {
        spawn_local(conn_.context(), service_peer_stream(id));
        return;
    }
    if (!inline_wire_)
        inline_wire_.emplace(initial_request_read_size);
    auto& wire = *inline_wire_;
    wire.clear();
    auto hand_off = [&](bool fin, std::shared_ptr<channel<std::monostate>> waiter = nullptr)
    {
        resumed_stream resumed{std::move(wire), fin, std::move(waiter)};
        inline_wire_.reset();
        spawn_local(conn_.context(), service_peer_stream(id, std::move(resumed)));
    };

    // Read what has arrived. A request that is not complete yet, or a read
    // that needs the coroutine, continues in service_peer_stream.
    const auto header_allowance = local_settings_.max_header_list_size == 0U
        ? 65536U
        : local_settings_.max_header_list_size;
    const auto maximum_wire = request_body_options_.max_bytes >
            std::numeric_limits<std::uint64_t>::max() - header_allowance
        ? std::numeric_limits<std::uint64_t>::max()
        : request_body_options_.max_bytes + header_allowance;
    for (;;)
    {
        const auto read_size = wire.readable_bytes() < initial_request_read_size
            ? initial_request_read_size - wire.readable_bytes()
            : stream_read_chunk_size;
        bool fin_reached = false;
        auto received = conn_.try_recv_with_fin(id, wire.prepare(read_size), fin_reached);
        if (!received || (!*received && received->error() == std::make_error_code(std::errc::operation_would_block)))
        {
            hand_off(false);
            return;
        }
        if (!*received)
        {
            // A reset stream or closed connection: the coroutine's read
            // reports it the same way and releases the stream.
            hand_off(false);
            return;
        }
        if (**received != 0U)
            wire.commit(**received);
        if (wire.readable_bytes() > maximum_wire)
        {
            ++active_streams_;
            spawn_local(conn_.context(), cancel_owned(id, 0x107U));
            return;
        }
        if (fin_reached || **received == 0U)
            break;
    }
    if (conn_.is_stream_cancelled(id))
    {
        ++active_streams_;
        spawn_local(conn_.context(), cancel_owned(id, 0U));
        return;
    }
    // Fast path for repeated stateless HTTP/3 requests: when the QPACK dynamic
    // table is empty (e.g. default qpack_max_table_capacity == 0) and no
    // blocked header blocks exist for this stream, identical wire bytes always
    // decode to the identical http3_request with zero decoder acknowledgements.
    const auto wire_view = wire.readable_view();
    auto hash_wire = [](byte_view v) noexcept -> std::uint64_t
    {
        std::uint64_t h = 14695981039346656037ULL;
        const auto* p = reinterpret_cast<const unsigned char*>(v.data());
        std::size_t n = v.size();
        while (n >= 8U)
        {
            std::uint64_t w{};
            std::memcpy(&w, p, 8U);
            h ^= w;
            h *= 1099511628211ULL;
            p += 8U;
            n -= 8U;
        }
        while (n-- > 0U)
        {
            h ^= *p++;
            h *= 1099511628211ULL;
        }
        return h;
    };

    const bool cacheable_wire =
        wire_view.size() >= 2U && wire_view.size() <= 512U &&
        decoder_.get_dynamic_table_size() == 0U &&
        (completed_headers_.empty() || completed_header_blocks(id).empty());
    const std::uint64_t wire_hash = cacheable_wire ? hash_wire(wire_view) : 0ULL;
    http3_request* active_request = nullptr;
    bool hit_wire_cache = false;
    if (cacheable_wire && stateless_wire_cache_any_)
    {
        const auto slot_idx = wire_hash & (stateless_wire_cache_slots - 1U);
        const auto& slot = stateless_wire_cache_[slot_idx];
        if (slot.hash == wire_hash && slot.wire.size() == wire_view.size() &&
            std::memcmp(slot.wire.data(), wire_view.data(), wire_view.size()) == 0)
        {
            const bool reusable =
                inline_cached_slot_idx_ == slot_idx &&
                inline_cached_hash_ == wire_hash &&
                inline_cached_request_.method == slot.request.method &&
                inline_cached_request_.path == slot.request.path &&
                inline_cached_request_.headers.size() == slot.request.headers.size() &&
                std::equal(inline_cached_request_.headers.begin(),
                    inline_cached_request_.headers.end(),
                    slot.request.headers.begin()) &&
                inline_cached_request_.body.empty() &&
                inline_cached_request_.trailers.empty();
            if (!reusable)
            {
                inline_cached_request_.method = slot.request.method;
                inline_cached_request_.path.assign(slot.request.path);
                inline_cached_request_.scheme.assign(slot.request.scheme);
                inline_cached_request_.host.assign(slot.request.host);
                inline_cached_request_.port = slot.request.port;
                inline_cached_request_.protocol.assign(slot.request.protocol);
                inline_cached_request_.version = slot.request.version;
                inline_cached_request_.headers = slot.request.headers;
                inline_cached_request_.priority = slot.request.priority;
                inline_cached_request_.body.clear();
                inline_cached_request_.trailers.clear();
                inline_cached_slot_idx_ = slot_idx;
                inline_cached_hash_ = wire_hash;
            }
            inline_cached_request_.request_stream = id;
            active_request = &inline_cached_request_;
            hit_wire_cache = true;
        }
    }

    std::expected<http3_request, std::error_code> parsed;
    if (!hit_wire_cache)
    {
        if (!request_header_mutex_.try_lock())
        {
            hand_off(true);
            return;
        }
        std::shared_ptr<channel<std::monostate>> qpack_waiter;
        {
            async_lock_guard header_guard{request_header_mutex_, std::adopt_lock};
            parsed = request_from_frames(decoder_, wire_view, id,
                completed_header_blocks(id), &inline_request_headers_,
                &inline_request_trailers_);
            // Decoder acknowledgements are left pending: run() commits them for
            // the whole accept batch before it flushes the responses.
            if (!parsed && parsed.error() == std::make_error_code(std::errc::resource_unavailable_try_again))
                qpack_waiter = qpack_waiter_for(qpack_waiters_, id);
            else
                qpack_waiters_.erase(id);
        }
        if (!parsed)
        {
            if (qpack_waiter)
            {
                hand_off(true, std::move(qpack_waiter));
                return;
            }
            ++active_streams_;
            spawn_local(conn_.context(), close_owned(id, parsed.error()));
            return;
        }
        if (cacheable_wire && parsed->body.empty() && parsed->trailers.empty() &&
            parsed->headers.size() <= 16U)
        {
            bool sensitive = false;
            for (const auto& [k, v] : parsed->headers)
            {
                (void)v;
                if (k.size() == 6U || k.size() == 13U || k.size() == 19U)
                {
                    auto eq_ci = [](std::string_view a, std::string_view b) noexcept
                    {
                        if (a.size() != b.size())
                            return false;
                        for (std::size_t i = 0; i < a.size(); ++i)
                        {
                            const auto c = static_cast<unsigned char>(a[i]);
                            if (static_cast<char>(c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c) != b[i])
                                return false;
                        }
                        return true;
                    };
                    if (eq_ci(k, "cookie") || eq_ci(k, "authorization") ||
                        eq_ci(k, "proxy-authorization"))
                    {
                        sensitive = true;
                        break;
                    }
                }
            }
            if (!sensitive)
            {
                auto& slot =
                    stateless_wire_cache_[wire_hash & (stateless_wire_cache_slots - 1U)];
                slot.hash = wire_hash;
                slot.wire.assign(wire_view.begin(), wire_view.end());
                slot.request = *parsed;
                stateless_wire_cache_any_ = true;
            }
        }
        active_request = &*parsed;
    }

    ++active_streams_;
    if (active_request->body.size() > request_body_options_.max_bytes)
    {
        spawn_local(conn_.context(), cancel_owned(id, 0x107U));
        return;
    }
    inline_response_.reset_for_reuse();
    auto& response = inline_response_;
    if (handler_(*active_request, response))
    {
        response.status = status::internal_server_error;
        response.body.clear();
        response.shared_body.reset();
        response.prepared_shared_wire.reset();
        response.static_headers.reset();
        response.prepared = nullptr;
    }

    // The synchronous handler has returned, so no valid request reference can
    // outlive this point. Keep the vector allocations for the next inline
    // request while the remaining response path uses only the method.
    const auto method = active_request->method;
    if (!hit_wire_cache)
    {
        inline_request_headers_ = std::move(parsed->headers);
        inline_request_headers_.clear();
        inline_request_trailers_ = std::move(parsed->trailers);
        inline_request_trailers_.clear();
    }

    // The common response (no pushes, no body producer, a consistent
    // length) is encoded and committed here; anything else, or a lock or
    // transport that is busy, finishes in a coroutine.
    const bool suppress_body = response_forbids_content(response.status,
        method == http_method::HEAD);
    if (response.prepared)
    {
        if (!valid_prepared_response(response))
        {
            spawn_local(conn_.context(), cancel_owned(id, 0U));
            return;
        }
        const auto payload = response.prepared->payload(suppress_body);
        const auto payload_bytes = std::as_bytes(std::span{payload});
        thread_local std::vector<std::byte> prepared_scratch;
        prepared_scratch.assign(payload_bytes.begin(), payload_bytes.end());
        auto sent = conn_.try_send_now(id, prepared_scratch, {}, true);
        if (!sent)
        {
            spawn_local(conn_.context(), respond_owned(
                id, method, std::move(response)));
            return;
        }
        if (!*sent)
        {
            spawn_local(conn_.context(), cancel_owned(id, 0U));
            return;
        }
        inline_writes_pending_ = true;
        finish_peer_stream(id, false);
        return;
    }
    if (response.prepared_shared_wire && !suppress_body &&
        response.pushes.empty() && response.trailers.empty() &&
        response.headers.empty() && !response.body_source)
    {
        thread_local std::vector<std::byte> empty_prefix;
        empty_prefix.clear();
        auto sent = conn_.try_send_now(id, empty_prefix, response.prepared_shared_wire, true);
        if (!sent)
        {
            spawn_local(conn_.context(), send_encoded_owned(
                id, {}, {}, std::move(response.prepared_shared_wire)));
            return;
        }
        if (!*sent)
        {
            spawn_local(conn_.context(), cancel_owned(id, 0U));
            return;
        }
        inline_writes_pending_ = true;
        finish_peer_stream(id, false);
        return;
    }
    const auto declared_length = response_declared_length(response);
    const auto buffered_body = buffered_response_body(response);
    const bool simple = response.pushes.empty() && !response.body_source &&
        declared_length && buffered_body &&
        (suppress_body || !*declared_length || **declared_length == buffered_body->size());
    if (!simple || !response_header_mutex_.try_lock())
    {
        spawn_local(conn_.context(), respond_owned(id, method, std::move(response)));
        return;
    }
    const bool shared = response.shared_body && !suppress_body && response.trailers.empty();
    auto encoded = shared ? response_headers_frame(encoder_, response, id)
                          : response_frames(encoder_, response, id, suppress_body);
    if (!encoded)
    {
        response_header_mutex_.unlock();
        spawn_local(conn_.context(), close_owned(id, encoded.error()));
        return;
    }
    std::shared_ptr<const std::string> shared_body;
    if (shared)
    {
        append_varint(static_cast<std::uint64_t>(http3_frame_type::data), *encoded);
        append_varint(static_cast<std::uint64_t>(response.shared_body->size()), *encoded);
        shared_body = response.shared_body;
    }
    auto instructions = encoder_.take_encoder_instructions();
    auto bytes = encoded->release();
    if (!instructions.empty())
    {
        // Keep the lock until the encoder stream carries the instructions.
        spawn_local(conn_.context(), send_encoded_owned(id, std::move(instructions), std::move(bytes), std::move(shared_body)));
        return;
    }
    response_header_mutex_.unlock();
    auto sent = conn_.try_send_now(id, bytes, shared_body, true);
    if (!sent)
    {
        spawn_local(conn_.context(), send_encoded_owned(id, {}, std::move(bytes), std::move(shared_body)));
        return;
    }
    if (!*sent)
    {
        spawn_local(conn_.context(), cancel_owned(id, 0U));
        return;
    }
    inline_writes_pending_ = true;
    finish_peer_stream(id, false);
}

auto read_varint(byte_view input, std::size_t& used)
    -> std::expected<std::uint64_t, std::error_code>
{
    if (input.empty())
        return std::unexpected(std::make_error_code(std::errc::message_size));
    const auto length = static_cast<std::size_t>(1U << (std::to_integer<std::uint8_t>(input.front()) >> 6U));
    if (input.size() < length)
        return std::unexpected(std::make_error_code(std::errc::message_size));
    std::uint64_t value = std::to_integer<std::uint8_t>(input.front()) & 0x3fU;
    for (std::size_t index = 1; index < length; ++index)
        value = (value << 8U) | std::to_integer<std::uint8_t>(input[index]);
    used = length;
    return value;
}

auto validate_peer_uni_stream_payload(quic_connection& connection,
    qpack_decoder& decoder, qpack_encoder& encoder,
    bool& control_seen, bool& settings_seen, bool& encoder_stream_seen,
    bool& decoder_stream_seen, bool& peer_datagram_enabled, bool& peer_connect_protocol_enabled,
    bool& peer_webtransport_enabled, std::optional<std::uint64_t>& peer_max_push_id,
    bool& received_goaway, std::uint64_t& goaway_stream_id,
    std::vector<std::uint64_t>* cancelled_push_ids,
    const bool peer_is_server, std::uint64_t type, byte_view payload,
    bool continuation, std::size_t& consumed)
    -> std::expected<void, std::error_code>
{
    consumed = 0U;
    switch (type)
    {
    case control_stream_type:
    {
        // The stream type can arrive before the first complete control frame.
        // Do not latch the stream as seen until its mandatory SETTINGS frame
        // has been decoded, otherwise a normal segmented QUIC delivery is
        // indistinguishable from a duplicate control stream.
        if ((!continuation && control_seen) ||
            (continuation && (!control_seen || !settings_seen)))
            return std::unexpected(std::make_error_code(std::errc::protocol_error));
        std::size_t offset{};
        while (offset < payload.size())
        {
            auto frame = decode_http3_frame(payload.subspan(offset));
            if (!frame)
            {
                if (frame.error() ==
                    std::make_error_code(std::errc::message_size))
                    break;
                return std::unexpected(frame.error());
            }
            offset += frame->second;
            if (const auto* settings = std::get_if<settings_frame>(&frame->first))
            {
                if (settings_seen)
                    return std::unexpected(std::make_error_code(std::errc::protocol_error));
                for (const auto& [identifier, setting_value] : settings->settings)
                {
                    if (identifier >= 0x02U && identifier <= 0x05U)
                        return std::unexpected(
                            std::make_error_code(std::errc::protocol_error));
                    if (!std::holds_alternative<std::uint64_t>(setting_value))
                        return std::unexpected(
                            std::make_error_code(std::errc::protocol_error));
                    const auto value = std::get<std::uint64_t>(setting_value);
                    if ((identifier == static_cast<std::uint64_t>(http3_setting_key::enable_connect_protocol) ||
                            identifier == static_cast<std::uint64_t>(http3_setting_key::h3_datagram) ||
                            identifier == static_cast<std::uint64_t>(http3_setting_key::enable_webtransport)) &&
                        value > 1U)
                        return std::unexpected(
                            std::make_error_code(std::errc::protocol_error));
                }
                // A peer-advertised capacity authorizes, but never requires,
                // dynamic-table use.  Keep the encoder in static/literal mode
                // until its encoder stream has a continuously consumed peer
                // decoder.  This preserves the QPACK ordering invariant: a
                // header block must not reference an insertion the peer has
                // not processed yet.
                const auto capacity = settings->settings.find(
                    static_cast<std::uint64_t>(
                        http3_setting_key::qpack_max_table_capacity));
                if (capacity != settings->settings.end())
                    encoder.set_max_table_capacity(
                        std::get<std::uint64_t>(capacity->second));
                auto blocked = settings->settings.find(static_cast<std::uint64_t>(http3_setting_key::qpack_blocked_streams));
                if (blocked != settings->settings.end() && std::holds_alternative<std::uint64_t>(blocked->second))
                    encoder.set_max_blocked_streams(std::get<std::uint64_t>(blocked->second));
                const auto datagram = settings->settings.find(
                    static_cast<std::uint64_t>(http3_setting_key::h3_datagram));
                peer_datagram_enabled = datagram != settings->settings.end() &&
                    std::get<std::uint64_t>(datagram->second) == 1U;
                const auto connect_protocol = settings->settings.find(
                    static_cast<std::uint64_t>(http3_setting_key::enable_connect_protocol));
                peer_connect_protocol_enabled = connect_protocol != settings->settings.end() &&
                    std::get<std::uint64_t>(connect_protocol->second) == 1U;
                const auto webtransport = settings->settings.find(
                    static_cast<std::uint64_t>(http3_setting_key::enable_webtransport));
                peer_webtransport_enabled = webtransport != settings->settings.end() &&
                    std::get<std::uint64_t>(webtransport->second) == 1U;
                settings_seen = true;
                control_seen = true;
            }
            else if (const auto* goaway = std::get_if<goaway_frame>(&frame->first))
            {
                // A server GOAWAY identifies a client-initiated bidirectional
                // stream (RFC 9114 §5.2); clients use a Push ID instead.
                if (!settings_seen || goaway->stream_id > goaway_stream_id ||
                    (peer_is_server && (goaway->stream_id & 0x03U) != 0U))
                    return std::unexpected(std::make_error_code(std::errc::protocol_error));
                received_goaway = true;
                goaway_stream_id = goaway->stream_id;
            }
            else if (const auto* max_push = std::get_if<max_push_id_frame>(&frame->first))
            {
                // Only clients advertise MAX_PUSH_ID. The value is monotonic
                // (RFC 9114 §7.2.7); accepting a decrease could make an
                // already promised resource spuriously illegal.
                if (!settings_seen || peer_is_server ||
                    (peer_max_push_id && max_push->max_push_id < *peer_max_push_id))
                    return std::unexpected(std::make_error_code(std::errc::protocol_error));
                peer_max_push_id = max_push->max_push_id;
            }
            else if (const auto* update = std::get_if<priority_update_frame>(&frame->first))
            {
                // This implementation schedules request streams. Push-priority
                // element IDs require server-push support and are therefore
                // rejected rather than silently applying a wrong stream ID.
                if (!settings_seen || (update->prioritized_element_id & 0x03U) != 0U)
                    return std::unexpected(std::make_error_code(std::errc::protocol_error));
                const auto priority = parse_http_priority(update->priority_field_value);
                if (!priority)
                    return std::unexpected(priority.error());
                if (!connection.set_stream_priority(update->prioritized_element_id,
                        priority->urgency, priority->incremental))
                    return std::unexpected(
                        std::make_error_code(std::errc::resource_unavailable_try_again));
            }
            else if (const auto* cancel = std::get_if<cancel_push_frame>(&frame->first))
            {
                // RFC 9114 only permits a client to cancel a server push.
                // The owning server session applies the collected IDs after
                // this parser finishes its non-suspending transition.
                if (!settings_seen || peer_is_server || !cancelled_push_ids)
                    return std::unexpected(std::make_error_code(std::errc::protocol_error));
                cancelled_push_ids->push_back(cancel->push_id);
            }
            // SETTINGS is mandatory and must be the first control frame.
            else if (!settings_seen || std::holds_alternative<data_frame>(frame->first) ||
                std::holds_alternative<headers_frame>(frame->first) ||
                std::holds_alternative<push_promise_frame>(frame->first))
            {
                return std::unexpected(std::make_error_code(std::errc::protocol_error));
            }
        }
        consumed = offset;
        if (!continuation && !settings_seen)
            return std::unexpected(std::make_error_code(std::errc::message_size));
        return {};
    }
    case qpack_encoder_stream_type:
        if ((!continuation && encoder_stream_seen) ||
            (continuation && !encoder_stream_seen))
            return std::unexpected(std::make_error_code(std::errc::protocol_error));
        if (!continuation)
            encoder_stream_seen = true;
        if (payload.empty())
            return {};
        consumed = payload.size();
        return decoder.process_encoder_instructions(payload);
    case qpack_decoder_stream_type:
        if ((!continuation && decoder_stream_seen) ||
            (continuation && !decoder_stream_seen))
            return std::unexpected(std::make_error_code(std::errc::protocol_error));
        if (!continuation)
            decoder_stream_seen = true;
        if (payload.empty())
            return {};
        consumed = payload.size();
        return encoder.process_decoder_instructions(payload);
    default:
        // Unknown unidirectional stream types are explicitly ignored by RFC 9114.
        consumed = payload.size();
        return {};
    }
}

auto validate_peer_uni_stream(quic_connection& connection,
    qpack_decoder& decoder, qpack_encoder& encoder,
    bool& control_seen, bool& settings_seen, bool& encoder_stream_seen,
    bool& decoder_stream_seen, bool& peer_datagram_enabled, bool& peer_connect_protocol_enabled,
    bool& peer_webtransport_enabled, std::optional<std::uint64_t>& peer_max_push_id,
    bool& received_goaway, std::uint64_t& goaway_stream_id,
    std::vector<std::uint64_t>* cancelled_push_ids,
    const bool peer_is_server, stream_id id, byte_view bytes,
    cnetmod::flat_map<stream_id, std::uint64_t>& stream_types,
    cnetmod::flat_map<stream_id, std::size_t>& processed_bytes)
    -> std::expected<void, std::error_code>
{
    if ((id & 0x02U) == 0U ||
        (((id & 0x01U) != 0U) != peer_is_server))
        return std::unexpected(std::make_error_code(std::errc::protocol_error));

    const auto processed = processed_bytes.find(id);
    if (processed != processed_bytes.end())
    {
        if (bytes.size() < processed->second)
            return std::unexpected(std::make_error_code(std::errc::protocol_error));
        if (bytes.size() == processed->second)
            return {};
        const auto type = stream_types.find(id);
        if (type == stream_types.end())
            return std::unexpected(std::make_error_code(std::errc::protocol_error));
        std::size_t consumed{};
        auto result = validate_peer_uni_stream_payload(connection, decoder, encoder,
            control_seen, settings_seen, encoder_stream_seen, decoder_stream_seen, peer_datagram_enabled,
            peer_connect_protocol_enabled, peer_webtransport_enabled, peer_max_push_id,
            received_goaway, goaway_stream_id, cancelled_push_ids, peer_is_server, type->second,
            bytes.subspan(processed->second), true, consumed);
        if (result)
            processed->second += consumed;
        return result;
    }

    std::size_t type_size{};
    auto type = read_varint(bytes, type_size);
    if (!type)
        return std::unexpected(type.error());
    std::size_t consumed{};
    auto result = validate_peer_uni_stream_payload(connection, decoder, encoder,
        control_seen, settings_seen, encoder_stream_seen, decoder_stream_seen, peer_datagram_enabled,
        peer_connect_protocol_enabled, peer_webtransport_enabled, peer_max_push_id,
        received_goaway, goaway_stream_id, cancelled_push_ids, peer_is_server, *type,
        bytes.subspan(type_size), false, consumed);
    if (result)
    {
        stream_types.emplace(id, *type);
        processed_bytes.emplace(id, type_size + consumed);
    }
    return result;
}

auto http3_server_session::close() -> task<void>
{
    if (!closing_)
    {
        closing_ = true;
        co_await conn_.async_close({}, "HTTP/3 server session closed");
    }
}

auto http3_server_session::send_goaway(stream_id last_stream) -> task<void>
{
    if (!control_stream_sent_)
        co_await run();
    if (!control_stream_)
        co_return;
    // Server GOAWAY carries a client-initiated bidirectional stream ID.
    if ((last_stream & 0x03U) != 0U)
    {
        co_await conn_.async_close(std::make_error_code(std::errc::protocol_error), "invalid HTTP/3 GOAWAY stream ID");
        co_return;
    }
    auto frame = encode_http3_frame(goaway_frame{last_stream, {}, {}});
    co_await control_stream_mutex_.lock();
    cnetmod::async_lock_guard guard{control_stream_mutex_, std::adopt_lock};
    (void)co_await conn_.async_send(*control_stream_, frame, false);
}

auto http3_server_session::update_priority(stream_id request_stream,
    http_priority priority) -> task<std::expected<void, std::error_code>>
{
    co_return co_await send_priority_update(conn_, control_stream_,
        control_stream_mutex_, published_priorities_, request_stream, priority);
}

auto http3_server_session::apply_push_cancellations(
    const std::vector<std::uint64_t>& ids) -> task<void>
{
    if (ids.empty())
        co_return;
    co_await push_cancellation_mutex_.lock();
    cnetmod::async_lock_guard guard{push_cancellation_mutex_, std::adopt_lock};
    for (const auto id : ids)
    {
        if (const auto active = active_push_cancellations_.find(id);
            active != active_push_cancellations_.end())
            active->second->cancel();
        else
            peer_cancelled_pushes_.insert_or_assign(id, true);
        if (push_cancellation_observer_)
        {
            try
            {
                push_cancellation_observer_(id);
            }
            catch (...)
            {
                // Observability must never alter HTTP/3 protocol behavior.
            }
        }
    }
}

auto http3_server_session::register_push_cancellation(std::uint64_t id,
    const std::shared_ptr<cnetmod::cancel_token>& token) -> task<void>
{
    co_await push_cancellation_mutex_.lock();
    cnetmod::async_lock_guard guard{push_cancellation_mutex_, std::adopt_lock};
    if (peer_cancelled_pushes_.erase(id) != 0U)
        token->cancel();
    else
        active_push_cancellations_.insert_or_assign(id, token);
}

auto http3_server_session::release_push_cancellation(std::uint64_t id)
    -> task<void>
{
    co_await push_cancellation_mutex_.lock();
    cnetmod::async_lock_guard guard{push_cancellation_mutex_, std::adopt_lock};
    active_push_cancellations_.erase(id);
    peer_cancelled_pushes_.erase(id);
}

auto http3_server_session::release_push_cancellation_owned(std::uint64_t id)
    -> task<void>
{
    const auto finished = scope_guard{[this]
        {
            stream_tasks_.done();
        }};
    co_await release_push_cancellation(id);
}

auto http3_server_session::send_pushes(stream_id parent_stream,
    const std::vector<http3_push>& pushes)
    -> task<std::expected<void, std::error_code>>
{
    if (pushes.empty())
        co_return {};

    for (const auto& push : pushes)
    {
        if (!push.response ||
            ((!push.response->body.empty() || push.response->shared_body) &&
                push.response->body_source) ||
            !buffered_response_body(*push.response))
            co_return std::unexpected(std::make_error_code(std::errc::invalid_argument));

        std::uint64_t push_id{};
        {
            // QPACK is connection-scoped, but an application body source can
            // await arbitrary I/O. Keep the serialization window to promise
            // and header encoding only so it cannot stall unrelated streams.
            co_await response_header_mutex_.lock();
            cnetmod::async_lock_guard header_guard{
                response_header_mutex_, std::adopt_lock};
            if (!peer_max_push_id_)
                co_return std::unexpected(
                    std::make_error_code(std::errc::operation_not_permitted));
            if (next_push_id_ > *peer_max_push_id_)
                co_return std::unexpected(std::make_error_code(std::errc::invalid_argument));
            push_id = next_push_id_++;
            auto promise_block = encoder_.encode(headers_for(push.request), parent_stream);
            if (!promise_block)
                co_return std::unexpected(promise_block.error());
            const auto promise = encode_http3_frame(push_promise_frame{
                push_id, *promise_block});
            const auto encoder_flush = co_await flush_qpack_encoder_instructions(
                conn_, encoder_, qpack_encoder_stream_);
            if (!encoder_flush)
                co_return std::unexpected(encoder_flush.error());
            const auto promise_sent = co_await conn_.async_send(parent_stream,
                promise, false);
            if (!promise_sent)
                co_return std::unexpected(promise_sent.error());
        }

        const auto stream = co_await conn_.async_open_stream(false);
        if (!stream)
            co_return std::unexpected(stream.error());
        if (push.priority && !conn_.set_stream_priority(*stream, push.priority->urgency, push.priority->incremental))
            co_return std::unexpected(
                std::make_error_code(std::errc::resource_unavailable_try_again));

        byte_buffer preface;
        append_varint(push_stream_type, preface);
        append_varint(push_id, preface);
        const auto retire_push = scope_guard{[this, stream]
            {
                (void)conn_.retire_stream(*stream);
            }};
        const bool suppress_body = response_forbids_content(push.response->status,
            push.request.method == http_method::HEAD);
        if (!push.response->body_source || suppress_body)
        {
            std::expected<byte_buffer, std::error_code> frames;
            {
                co_await response_header_mutex_.lock();
                cnetmod::async_lock_guard header_guard{
                    response_header_mutex_, std::adopt_lock};
                frames = response_frames(encoder_, *push.response, *stream,
                    suppress_body);
                if (!frames)
                    co_return std::unexpected(frames.error());
                const auto encoder_flush = co_await flush_qpack_encoder_instructions(
                    conn_, encoder_, qpack_encoder_stream_);
                if (!encoder_flush)
                    co_return std::unexpected(encoder_flush.error());
            }
            preface.insert(preface.end(), frames->begin(), frames->end());
            const auto sent = co_await conn_.async_send(*stream, preface, true);
            if (!sent)
                co_return std::unexpected(sent.error());
            continue;
        }

        const auto declared_length = response_declared_length(*push.response);
        if (!declared_length)
            co_return std::unexpected(declared_length.error());
        auto expected_length = push.response->body_source->content_length();
        if (!expected_length && *declared_length)
            expected_length = **declared_length;
        if (expected_length && *declared_length && *expected_length != **declared_length)
            co_return std::unexpected(std::make_error_code(std::errc::invalid_argument));

        std::expected<byte_buffer, std::error_code> headers;
        {
            co_await response_header_mutex_.lock();
            cnetmod::async_lock_guard header_guard{
                response_header_mutex_, std::adopt_lock};
            headers = response_headers_frame(encoder_, *push.response, *stream);
            if (!headers)
                co_return std::unexpected(headers.error());
            const auto encoder_flush = co_await flush_qpack_encoder_instructions(
                conn_, encoder_, qpack_encoder_stream_);
            if (!encoder_flush)
                co_return std::unexpected(encoder_flush.error());
        }
        preface.insert(preface.end(), headers->begin(), headers->end());
        const auto sent_headers = co_await conn_.async_send(*stream, preface, false);
        if (!sent_headers)
            co_return std::unexpected(sent_headers.error());

        auto token = std::make_shared<cancel_token>();
        co_await register_push_cancellation(push_id, token);
        // The body source can wait on a database, cache, or another
        // coroutine.  Do not await it in the parent response path: doing so
        // postpones the parent HEADERS and makes CANCEL_PUSH impossible to
        // issue before DATA has already been emitted.
        stream_tasks_.add();
        spawn(conn_.context(), send_push_body(push_id, *stream, push.response, expected_length, std::move(token)));
    }
    co_return {};
}

auto http3_server_session::send_push_body(std::uint64_t push_id,
    stream_id stream, std::shared_ptr<http3_response> response,
    std::optional<std::uint64_t> expected_length,
    std::shared_ptr<cancel_token> token) -> task<void>
{
    const auto finished = scope_guard{[this]
        {
            stream_tasks_.done();
        }};
    conn_.register_stream_cancellation(stream, *token);
    const auto unregister = scope_guard{[this, stream]
        {
            conn_.unregister_stream_cancellation(stream);
        }};
    const auto release = scope_guard{[this, push_id]
        {
            stream_tasks_.add();
            spawn(conn_.context(), release_push_cancellation_owned(push_id));
        }};

    std::uint64_t sent_length{};
    for (;;)
    {
        if (token->is_cancelled())
        {
            (void)co_await conn_.async_cancel_stream(stream);
            co_return;
        }
        auto next = co_await response->body_source->next(*token);
        if (!next)
            break;
        const auto chunk = next->view();
        if (chunk.empty())
            continue;
        if (expected_length && (sent_length > *expected_length || chunk.size() > *expected_length - sent_length))
        {
            (void)co_await conn_.async_cancel_stream(stream);
            co_return;
        }
        const auto sent = co_await conn_.async_send(stream,
            encode_http3_frame(data_frame{chunk}), false);
        if (!sent)
            co_return;
        sent_length += chunk.size();
    }
    if (token->is_cancelled() ||
        (expected_length && sent_length != *expected_length))
    {
        (void)co_await conn_.async_cancel_stream(stream);
        co_return;
    }
    if (response->trailers.empty())
    {
        (void)co_await conn_.async_send(stream, std::span<const std::byte>{}, true);
        co_return;
    }

    std::expected<byte_buffer, std::error_code> trailers;
    {
        co_await response_header_mutex_.lock();
        cnetmod::async_lock_guard header_guard{
            response_header_mutex_, std::adopt_lock};
        trailers = response_trailers_frame(encoder_, *response, stream);
        if (!trailers)
        {
            (void)co_await conn_.async_cancel_stream(stream);
            co_return;
        }
        const auto encoder_flush = co_await flush_qpack_encoder_instructions(
            conn_, encoder_, qpack_encoder_stream_);
        if (!encoder_flush)
        {
            (void)co_await conn_.async_cancel_stream(stream);
            co_return;
        }
    }
    (void)co_await conn_.async_send(stream, *trailers, true);
}

auto http3_server_session::get_active_streams_count() const noexcept -> std::size_t
{
    return active_streams_;
}


auto http3_server_session::datagrams_enabled() const noexcept -> bool
{
    return local_settings_.enable_datagram && peer_settings_seen_ && peer_datagram_enabled_;
}

auto http3_server_session::webtransport_enabled() const noexcept -> bool
{
    return datagrams_enabled() && local_settings_.enable_connect_protocol &&
        local_settings_.enable_webtransport && peer_connect_protocol_enabled_ &&
        peer_webtransport_enabled_;
}

auto http3_server_session::route_webtransport_stream(stream_id id, byte_view bytes,
    bool unidirectional) -> std::expected<bool, std::error_code>
{
    if (!unidirectional)
    {
        auto session_id = quic::decode_varint(bytes);
        if (!session_id)
        {
            if (session_id.error() == std::make_error_code(std::errc::bad_message))
                return std::unexpected(std::make_error_code(std::errc::message_size));
            return false;
        }
        if (session_id->first == webtransport_legacy_bidirectional_stream_type)
        {
            session_id = quic::decode_varint(bytes.subspan(session_id->second));
            if (!session_id)
                return std::unexpected(std::make_error_code(std::errc::message_size));
        }
        // A valid WebTransport child preface can arrive before the CONNECT
        // coroutine publishes its session in `webtransport_sessions_`.  Keep
        // the stream unclassified and let the caller wait for registration;
        // treating it as an HTTP request permanently loses the preface.
        if (is_webtransport_session_id(session_id->first) &&
            !webtransport_sessions_.contains(static_cast<stream_id>(session_id->first)))
            return std::unexpected(std::make_error_code(std::errc::resource_unavailable_try_again));
        const auto session = webtransport_sessions_.find(static_cast<stream_id>(session_id->first));
        if (session == webtransport_sessions_.end())
            return false;
        if (!is_webtransport_session_id(session_id->first))
            return std::unexpected(std::make_error_code(std::errc::protocol_error));
        session->second->owned_streams.insert(id);
        if (!session->second->streams.try_send(id))
        {
            session->second->owned_streams.erase(id);
            return std::unexpected(std::make_error_code(std::errc::protocol_error));
        }

        return true;
    }
    const auto type = quic::decode_varint(bytes);
    if (!type)
        return std::unexpected(std::make_error_code(std::errc::message_size));
    if (type->first != webtransport_unidirectional_stream_type)
        return false;
    const auto session_id = quic::decode_varint(bytes.subspan(type->second));
    if (!session_id)
        return std::unexpected(std::make_error_code(std::errc::message_size));
    if (!webtransport_sessions_.contains(static_cast<stream_id>(session_id->first)))
        return std::unexpected(std::make_error_code(std::errc::resource_unavailable_try_again));
    const auto session = webtransport_sessions_.find(static_cast<stream_id>(session_id->first));
    if (session == webtransport_sessions_.end() || !is_webtransport_session_id(session_id->first))
    {
        return std::unexpected(std::make_error_code(std::errc::protocol_error));
    }
    session->second->owned_streams.insert(id);
    if (!session->second->streams.try_send(id))
    {
        session->second->owned_streams.erase(id);
        return std::unexpected(std::make_error_code(std::errc::protocol_error));
    }

    return true;
}

auto http3_server_session::send_datagram(std::uint64_t context_id, byte_view payload)
    -> task<std::expected<void, std::error_code>>
{
    if (!datagrams_enabled())
        co_return std::unexpected(std::make_error_code(std::errc::not_supported));
    const auto wire = encode_http_datagram({context_id, payload});
    co_return co_await conn_.async_send_datagram(wire);
}

auto http3_server_session::receive_datagram()
    -> task<std::expected<std::pair<std::uint64_t, std::vector<std::byte>>, std::error_code>>
{
    if (!datagrams_enabled())
        co_return std::unexpected(std::make_error_code(std::errc::not_supported));
    start_datagram_dispatcher();
    auto datagram = co_await http_datagrams_.receive();
    if (!datagram)
        co_return std::unexpected(std::make_error_code(std::errc::not_connected));
    co_return std::move(*datagram);
}

void http3_server_session::start_datagram_dispatcher()
{
    if (datagram_dispatcher_started_)
        return;
    datagram_dispatcher_started_ = true;
    stream_tasks_.add();
    spawn(conn_.context(), dispatch_datagrams());
}

auto http3_server_session::dispatch_datagrams() -> task<void>
{
    const auto finished = scope_guard{[this]
        {
            stream_tasks_.done();
        }};
    while (!closing_ && !conn_.is_closed())
    {
        auto wire = co_await conn_.async_receive_datagram();
        if (!wire)
            break;
        auto decoded = decode_http_datagram(byte_view{wire->data(), wire->size()});
        if (!decoded)
            continue;
        std::vector<std::byte> payload(decoded->payload.begin(), decoded->payload.end());
        const auto session_id = webtransport_session_id_from_datagram_context(decoded->context_id);
        if (session_id)
        {
            if (const auto session = webtransport_sessions_.find(*session_id);
                session != webtransport_sessions_.end() && !session->second->closed.load())
            {
                (void)session->second->datagrams.try_send(std::move(payload));
                continue;
            }
        }
        (void)http_datagrams_.try_send(
            std::pair{decoded->context_id, std::move(payload)});
    }
    http_datagrams_.close();
    for (auto& [_, session] : webtransport_sessions_)
        session->datagrams.close();
}


auto http3_server_session::take_peer_unidirectional_consumed_bytes(stream_id id) noexcept
    -> std::size_t
{
    const auto cursor = peer_unidirectional_stream_bytes_.find(id);
    return cursor == peer_unidirectional_stream_bytes_.end() ? 0U
                                                             : std::exchange(cursor->second, 0U);
}

auto http3_server_session::finish_peer_unidirectional_stream(stream_id id) -> task<void>
{
    const auto type = peer_unidirectional_stream_types_.find(id);
    const bool critical = type != peer_unidirectional_stream_types_.end() &&
        (type->second == control_stream_type || type->second == qpack_encoder_stream_type ||
            type->second == qpack_decoder_stream_type);
    if (critical && !conn_.is_closed())
        co_await conn_.async_close(std::error_code{0x104, std::generic_category()},
            "HTTP/3 critical stream closed", true);
    peer_unidirectional_stream_types_.erase(id);
    peer_unidirectional_stream_bytes_.erase(id);
    (void)conn_.retire_stream(id);
}


auto http3_server_session::process_peer_unidirectional_stream(stream_id id,
    byte_view bytes) -> task<std::expected<void, std::error_code>>
{
    // Peer streams are serviced in independent coroutines. QPACK encoder
    // instructions mutate `decoder_` and therefore serialize only with
    // request HEADERS; decoder instructions mutate `encoder_` and serialize
    // only with response HEADERS. The control stream must not take either
    // gate: a request handler may wait for CANCEL_PUSH while its response is
    // pending, and gating that control frame behind response serialization
    // creates a protocol-level dependency cycle.
    std::uint64_t peer_stream_type{};
    if (const auto known = peer_unidirectional_stream_types_.find(id);
        known != peer_unidirectional_stream_types_.end())
    {
        peer_stream_type = known->second;
    }
    else
    {
        std::size_t type_size{};
        const auto decoded = read_varint(bytes, type_size);
        if (!decoded)
            co_return std::unexpected(decoded.error());
        peer_stream_type = *decoded;
        peer_unidirectional_stream_types_.try_emplace(id, peer_stream_type);
    }

    std::vector<std::uint64_t> cancelled_push_ids;
    const auto validate = [&]
    {
        return validate_peer_uni_stream(conn_, decoder_, encoder_,
            peer_control_stream_seen_, peer_settings_seen_,
            peer_qpack_encoder_stream_seen_, peer_qpack_decoder_stream_seen_,
            peer_datagram_enabled_, peer_connect_protocol_enabled_,
            peer_webtransport_enabled_, peer_max_push_id_, received_goaway_,
            goaway_stream_id_, &cancelled_push_ids, false, id, bytes,
            peer_unidirectional_stream_types_, peer_unidirectional_stream_bytes_);
    };

    std::expected<void, std::error_code> result;
    std::vector<stream_id> unblocked;
    if (peer_stream_type == qpack_encoder_stream_type)
    {
        co_await request_header_mutex_.lock();
        cnetmod::async_lock_guard guard{request_header_mutex_, std::adopt_lock};
        result = validate();
        if (result)
        {
            auto completed = decoder_.take_completed_header_blocks();
            for (auto& block : completed)
            {
                completed_headers_[block.stream_id].push_back(std::move(block.headers));
                unblocked.push_back(block.stream_id);
            }
        }
    }
    else if (peer_stream_type == qpack_decoder_stream_type)
    {
        co_await response_header_mutex_.lock();
        cnetmod::async_lock_guard guard{response_header_mutex_, std::adopt_lock};
        result = validate();
    }
    else
    {
        result = validate();
    }
    for (const auto stream : unblocked)
        notify_qpack_waiter(qpack_waiters_, stream);
    if (result && peer_stream_type == qpack_encoder_stream_type)
        result = co_await flush_qpack_decoder_instructions(conn_, decoder_, qpack_decoder_stream_);
    if (result)
    {
        co_await apply_push_cancellations(cancelled_push_ids);
    }
    co_return result;
}


} // namespace cnetmod::http::v3
