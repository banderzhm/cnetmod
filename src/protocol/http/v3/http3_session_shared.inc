// Internal shared helpers for cnetmod.protocol.http.v3.session.
namespace {

    [[nodiscard]] constexpr auto response_forbids_content(int status_code,
        bool head_request) noexcept -> bool
    {
        return head_request || (status_code >= 100 && status_code < 200) ||
            status_code == 204 || status_code == 304;
    }

    auto response_declared_length(const http3_response& response)
        -> std::expected<std::optional<std::uint64_t>, std::error_code>
    {
        const auto field = response.headers.find("content-length");
        if (field == response.headers.end())
            return std::nullopt;
        const auto text = std::string_view{field->second};
        if (text.empty())
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        std::uint64_t length{};
        const auto [end, error] = std::from_chars(
            text.data(), text.data() + text.size(), length);
        if (error != std::errc{} || end != text.data() + text.size())
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        return length;
    }

    auto buffered_response_body(const http3_response& response)
        -> std::expected<std::string_view, std::error_code>
    {
        if (response.shared_body && !response.body.empty())
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        if (response.shared_body)
            return std::string_view{*response.shared_body};
        return std::string_view{response.body};
    }

    // RFC 9297 uses a Quarter Stream ID as the HTTP Datagram context ID for
    // request/response streams. A WebTransport session is identified by its
    // CONNECT stream, so its context ID is the QUIC stream ID divided by four.
    [[nodiscard]] constexpr auto webtransport_datagram_context_id(stream_id session_id) noexcept
        -> std::uint64_t
    {
        return static_cast<std::uint64_t>(session_id) / 4U;
    }

    [[nodiscard]] constexpr auto webtransport_session_id_from_datagram_context(
        std::uint64_t context_id) noexcept -> std::optional<stream_id>
    {
        if (context_id > std::numeric_limits<stream_id>::max() / 4U)
            return std::nullopt;
        return static_cast<stream_id>(context_id * 4U);
    }

    class qpack_wait_cancellation
    {
    public:
        qpack_wait_cancellation(io_context& io, cancel_token& token,
            std::shared_ptr<channel<std::monostate>> progress)
            : io_(io), token_(token), progress_(std::move(progress))
        {
            node_.callback_arg = this;
            node_.callback = [](void* value)
            {
                auto& self = *static_cast<qpack_wait_cancellation*>(value);
                self.dispatched_ = true;
                const auto waiter = self.waiter_;
                auto progress = self.progress_;
                // Sending may resume and destroy this registration.
                (void)progress->try_send({});
                if (waiter)
                    waiter.resume();
            };
            const auto notify = [](void* value) noexcept
            {
                auto& self = *static_cast<qpack_wait_cancellation*>(value);
                self.io_.post_node_raw(&self.node_);
            };
            if (!token_.register_callback(this, notify))
                notify(this);
        }

        auto await_ready() noexcept -> bool
        {
            return token_.complete_callback(this) || dispatched_;
        }

        void await_suspend(std::coroutine_handle<> waiter) noexcept
        {
            waiter_ = waiter;
        }

        void await_resume() noexcept
        {
            token_.finish_callback(this);
        }

    private:
        io_context& io_;
        cancel_token& token_;
        std::shared_ptr<channel<std::monostate>> progress_;
        post_node node_;
        std::coroutine_handle<> waiter_;
        bool dispatched_{};
    };

    // Only the streaming response has two concurrent cancellable operations.
    // Keep the caller's single callback slot for this owner-thread adapter;
    // downstream application IO and the receive pump each use their own slot.
    class streaming_cancellation
    {
    public:
        streaming_cancellation(io_context& io, cancel_token& parent)
            : io_(io), parent_(parent)
        {
            node_.callback_arg = this;
            node_.callback = [](void* value)
            {
                auto& self = *static_cast<streaming_cancellation*>(value);
                if (self.parent_.reason() == cancellation_reason::deadline_exceeded)
                {
                    self.handler.cancel_due_to_deadline();
                    self.pump.cancel_due_to_deadline();
                }
                else
                {
                    self.handler.cancel();
                    self.pump.cancel();
                }
                // Either child can resume the enclosing coroutine inline.
                // Its join must wait until BOTH dispatches have completed.
                self.dispatched_ = true;
                const auto waiter = self.waiter_;
                if (waiter)
                    waiter.resume();
            };
            const auto notify = [](void* value) noexcept
            {
                auto& self = *static_cast<streaming_cancellation*>(value);
                self.io_.post_node_raw(&self.node_);
            };
            if (!parent_.register_callback(this, notify))
                notify(this);
        }

        auto await_ready() noexcept -> bool
        {
            return parent_.complete_callback(this) || dispatched_;
        }

        void await_suspend(std::coroutine_handle<> waiter) noexcept
        {
            waiter_ = waiter;
        }

        void await_resume() noexcept
        {
            parent_.finish_callback(this);
        }

        cancel_token handler;
        cancel_token pump;

    private:
        io_context& io_;
        cancel_token& parent_;
        post_node node_;
        std::coroutine_handle<> waiter_;
        bool dispatched_{};
    };

    auto wait_for_qpack_progress(io_context& io,
        std::shared_ptr<channel<std::monostate>> progress,
        cnetmod::cancel_token& token)
        -> task<std::expected<void, std::error_code>>
    {
        if (token.is_cancelled())
            co_return std::unexpected(cnetmod::make_error_code(cnetmod::errc::operation_aborted));
        qpack_wait_cancellation cancellation{io, token, progress};
        const auto notification = co_await progress->receive();
        co_await cancellation;
        if (token.is_cancelled())
            co_return std::unexpected(cnetmod::make_error_code(cnetmod::errc::operation_aborted));
        if (!notification)
            co_return std::unexpected(std::make_error_code(std::errc::not_connected));
        co_return {};
    }

    template <typename Function> class scope_guard
    {
    public:
        explicit scope_guard(Function function)
            : function_(std::move(function))
        {
        }

        ~scope_guard()
        {
            function_();
        }

        scope_guard(const scope_guard&) = delete;
        auto operator=(const scope_guard&) -> scope_guard& = delete;

    private:
        Function function_;
    };

    constexpr std::uint64_t control_stream_type = 0x00;
    constexpr std::uint64_t push_stream_type = 0x01;
    constexpr std::uint64_t qpack_encoder_stream_type = 0x02;
    constexpr std::uint64_t qpack_decoder_stream_type = 0x03;
    constexpr std::size_t stream_read_chunk_size = 2048;
    constexpr std::size_t initial_request_read_size = 256;

    auto append_varint(std::uint64_t value, byte_buffer& out) -> void
    {
        const auto encoded = quic::encode_varint(value);
        if (!encoded)
            return;
        out.insert(out.end(), encoded->first.begin(),
            encoded->first.begin() + static_cast<std::ptrdiff_t>(encoded->second));
    }

    auto settings_frame_for(const http3_settings& settings) -> byte_buffer
    {
        settings_frame frame;
        if (settings.max_header_list_size != 0U)
            frame.settings.emplace(static_cast<std::uint64_t>(http3_setting_key::max_header_list_size), settings.max_header_list_size);
        if (settings.qpack_max_table_capacity != 0U)
            frame.settings.emplace(static_cast<std::uint64_t>(http3_setting_key::qpack_max_table_capacity), settings.qpack_max_table_capacity);
        if (settings.qpack_blocked_streams != 0U)
            frame.settings.emplace(static_cast<std::uint64_t>(http3_setting_key::qpack_blocked_streams), settings.qpack_blocked_streams);
        if (settings.enable_datagram)
            frame.settings.emplace(static_cast<std::uint64_t>(http3_setting_key::h3_datagram), 1U);
        // Chrome WebTransport deployments still gate the feature on their
        // former Datagram SETTINGS identifier.  Keep the RFC 9297 setting
        // above authoritative; peers that do not know this identifier ignore
        // it as required by HTTP/3.
        if (settings.enable_webtransport)
            frame.settings.emplace(static_cast<std::uint64_t>(http3_setting_key::h3_datagram_chrome_legacy), 1U);
        if (settings.enable_connect_protocol)
            frame.settings.emplace(static_cast<std::uint64_t>(http3_setting_key::enable_connect_protocol), 1U);
        if (settings.enable_webtransport)
            frame.settings.emplace(static_cast<std::uint64_t>(http3_setting_key::enable_webtransport), 1U);
        if (settings.webtransport_max_sessions != 0U)
            frame.settings.emplace(static_cast<std::uint64_t>(http3_setting_key::webtransport_max_sessions),
                settings.webtransport_max_sessions);
        return encode_http3_frame(frame);
    }

    auto format_http3_authority(std::string_view scheme, std::string_view host,
        std::uint16_t port) -> std::string
    {
        std::string authority;
        const bool is_ipv6_literal =
            host.find(':') != std::string_view::npos && !host.starts_with('[');
        authority.reserve(host.size() + (is_ipv6_literal ? 8U : 6U));
        if (is_ipv6_literal)
            authority.push_back('[');
        authority.append(host);
        if (is_ipv6_literal)
            authority.push_back(']');
        const bool is_default_port =
            port == 0U ||
            (scheme == "https" && port == 443U) ||
            (scheme == "http" && port == 80U);
        if (!is_default_port)
        {
            authority.push_back(':');
            authority += std::to_string(port);
        }
        return authority;
    }

    auto headers_for(const http3_request& request) -> std::vector<header_field>
    {
        std::vector<header_field> headers;
        // Four pseudo-fields are emitted for every ordinary request, plus an
        // optional extended-CONNECT protocol field. Reserve them alongside
        // user headers so client-side request construction stays allocation
        // bounded on the common HTTP/3 path.
        headers.reserve(request.headers.size() + 4U +
            (request.protocol.empty() ? 0U : 1U));
        headers.push_back({":method", std::string{method_to_string(request.method)}});
        if (!request.protocol.empty())
            headers.push_back({":protocol", request.protocol});
        headers.push_back({":scheme", request.scheme});
        headers.push_back({":authority",
            format_http3_authority(request.scheme, request.host, request.port)});
        headers.push_back({":path", request.path.empty() ? "/" : request.path});
        for (const auto& [name, value] : request.headers)
        {
            if (name.starts_with(':'))
                continue;
            // RFC 9114 §4.2: field names MUST be converted to lowercase prior
            // to QPACK encoding; connection-specific headers are prohibited.
            std::string lower_name;
            lower_name.reserve(name.size());
            for (const unsigned char ch : name)
            {
                lower_name.push_back(
                    (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch + ('a' - 'A')) : static_cast<char>(ch));
            }
            if (lower_name == "transfer-encoding" || lower_name == "connection" ||
                lower_name == "keep-alive" || lower_name == "proxy-connection" ||
                lower_name == "upgrade" || lower_name == "host")
                continue;
            headers.push_back({std::move(lower_name), value});
        }
        return headers;
    }

    auto send_control_stream(quic_connection& connection, const http3_settings& settings)
        -> task<std::expected<stream_id, std::error_code>>
    {
        auto stream = co_await connection.async_open_stream(false);
        if (!stream)
            co_return std::unexpected(stream.error());
        byte_buffer bytes;
        append_varint(control_stream_type, bytes);
        auto settings_bytes = settings_frame_for(settings);
        bytes.insert(bytes.end(), settings_bytes.begin(), settings_bytes.end());
        auto sent = co_await connection.async_send(*stream, bytes, false);
        if (!sent)
            co_return std::unexpected(sent.error());
        co_return *stream;
    }

    auto send_priority_update(quic_connection& connection,
        std::optional<stream_id> control_stream, cnetmod::async_mutex& control_mutex,
        cnetmod::flat_map<stream_id, http_priority>& published_priorities,
        stream_id request_stream, http_priority priority)
        -> task<std::expected<void, std::error_code>>
    {
        // RFC 9218 distinguishes a request-stream element ID from a Push ID.
        // This API schedules request streams only; Push IDs intentionally use
        // the response's explicit http3_push::priority when that is added.
        if ((request_stream & 0x03U) != 0U || priority.urgency > 7U)
            co_return std::unexpected(std::make_error_code(std::errc::invalid_argument));

        if (!connection.set_stream_priority(request_stream, priority.urgency,
                priority.incremental))
            co_return std::unexpected(
                std::make_error_code(std::errc::resource_unavailable_try_again));
        co_await control_mutex.lock();
        cnetmod::async_lock_guard guard{control_mutex, std::adopt_lock};
        if (!control_stream)
            co_return std::unexpected(std::make_error_code(std::errc::not_connected));
        if (const auto current = published_priorities.find(request_stream);
            current != published_priorities.end() &&
            current->second.urgency == priority.urgency &&
            current->second.incremental == priority.incremental)
            co_return {};
        const auto frame = encode_http3_frame(priority_update_frame{
            request_stream, format_http_priority(priority)});
        const auto sent = co_await connection.async_send(*control_stream,
            frame, false);
        if (!sent)
            co_return std::unexpected(sent.error());
        published_priorities.insert_or_assign(request_stream, priority);
        co_return {};
    }

    auto send_unidirectional_stream_type(quic_connection& connection, std::uint64_t type)
        -> task<std::expected<stream_id, std::error_code>>
    {
        auto stream = co_await connection.async_open_stream(false);
        if (!stream)
            co_return std::unexpected(stream.error());
        // HTTP/3 control and QPACK streams are connection-critical.  Their
        // instructions can unblock every request stream, so they must not sit
        // behind application streams whose RFC 9218 urgency was raised.
        if (!connection.set_stream_priority(*stream, 0U, false))
            co_return std::unexpected(
                std::make_error_code(std::errc::resource_unavailable_try_again));
        byte_buffer preface;
        append_varint(type, preface);
        auto sent = co_await connection.async_send(*stream, preface, false);
        if (!sent)
            co_return std::unexpected(sent.error());
        co_return *stream;
    }

    auto initialize_qpack_streams(quic_connection& connection,
        std::optional<stream_id>& encoder_stream, std::optional<stream_id>& decoder_stream)
        -> task<std::expected<void, std::error_code>>
    {
        if (!encoder_stream)
        {
            auto opened = co_await send_unidirectional_stream_type(connection, qpack_encoder_stream_type);
            if (!opened)
                co_return std::unexpected(opened.error());
            encoder_stream = *opened;
        }
        if (!decoder_stream)
        {
            auto opened = co_await send_unidirectional_stream_type(connection, qpack_decoder_stream_type);
            if (!opened)
                co_return std::unexpected(opened.error());
            decoder_stream = *opened;
        }
        co_return {};
    }

    auto flush_qpack_encoder_instructions(quic_connection& connection, qpack_encoder& encoder,
        const std::optional<stream_id>& stream) -> task<std::expected<void, std::error_code>>
    {
        const auto instructions = encoder.take_encoder_instructions();
        if (instructions.empty())
            co_return {};
        if (!stream)
            co_return std::unexpected(std::make_error_code(std::errc::protocol_error));
        auto sent = co_await connection.async_send(*stream, instructions, false);
        if (!sent)
            co_return std::unexpected(sent.error());
        co_return {};
    }

    auto qpack_waiter_for(std::unordered_map<stream_id,
                              std::shared_ptr<channel<std::monostate>>>& waiters,
        stream_id stream) -> std::shared_ptr<channel<std::monostate>>
    {
        auto [position, inserted] = waiters.try_emplace(stream);
        if (inserted || !position->second)
            position->second = std::make_shared<channel<std::monostate>>(1);
        return position->second;
    }

    auto notify_qpack_waiter(std::unordered_map<stream_id,
                                 std::shared_ptr<channel<std::monostate>>>& waiters,
        stream_id stream) -> void
    {
        if (const auto waiter = waiters.find(stream); waiter != waiters.end())
        {
            auto progress = waiter->second;
            (void)progress->try_send({});
        }
    }

    [[maybe_unused]] auto close_qpack_waiters(std::unordered_map<stream_id,
        std::shared_ptr<channel<std::monostate>>>& waiters) -> void
    {
        auto pending = std::move(waiters);
        waiters.clear();
        for (const auto& [_, progress] : pending)
            progress->close();
    }

    auto flush_qpack_decoder_instructions(quic_connection& connection, qpack_decoder& decoder,
        const std::optional<stream_id>& stream) -> task<std::expected<void, std::error_code>>
    {
        const auto instructions = decoder.take_decoder_instructions();
        if (instructions.empty())
            co_return {};
        if (!stream)
            co_return std::unexpected(std::make_error_code(std::errc::protocol_error));
        // Section Acknowledgements and Insert Count Increments carry no
        // latency requirement (RFC 9204 4.4). Let them ride on the packet of
        // the response that follows instead of a packet of their own.
        if (connection.try_queue_send(*stream, instructions))
            co_return {};
        auto sent = co_await connection.async_send(*stream, instructions, false);
        if (!sent)
            co_return std::unexpected(sent.error());
        co_return {};
    }

    auto wait_for_peer_qpack_progress(quic_connection& connection,
        qpack_decoder& decoder, const std::optional<stream_id>& decoder_stream,
        stream_id id, std::shared_ptr<channel<std::monostate>> progress,
        cnetmod::cancel_token* existing_token = nullptr)
        -> task<std::expected<void, std::error_code>>
    {
        cnetmod::cancel_token local_token;
        auto& token = existing_token ? *existing_token : local_token;
        if (!existing_token)
            connection.register_stream_cancellation(id, token);
        scope_guard unregister{[&connection, id, existing_token]
            {
                if (!existing_token)
                    connection.unregister_stream_cancellation(id);
            }};
        auto result = co_await wait_for_qpack_progress(connection.context(), progress, token);
        if (!result && decoder.cancel_blocked_stream(id) && !connection.is_closed())
            (void)co_await flush_qpack_decoder_instructions(connection, decoder, decoder_stream);
        co_return result;
    }

    struct request_header_state
    {
        http3_request& request;
        bool is_trailer;
        bool& method_seen;
        bool& scheme_seen;
        bool& path_seen;
        bool& authority_seen;
    };

    auto consume_request_header_value(request_header_state& state,
        std::string_view name, std::string_view value,
        std::string* owned_name = nullptr, std::string* owned_value = nullptr)
        -> std::expected<void, std::error_code>
    {
        auto& request = state.request;
        const auto take_name = [name, owned_name]
        {
            return owned_name ? std::move(*owned_name) : std::string{name};
        };
        const auto take_value = [value, owned_value]
        {
            return owned_value ? std::move(*owned_value) : std::string{value};
        };
        if (!state.is_trailer && name == ":method")
        {
            if (state.method_seen)
                return std::unexpected(std::make_error_code(std::errc::protocol_error));
            auto method = string_to_method(value);
            if (!method)
                return std::unexpected(std::make_error_code(std::errc::protocol_error));
            request.method = *method;
            state.method_seen = true;
        }
        else if (name == ":path")
        {
            if (state.is_trailer || state.path_seen)
                return std::unexpected(std::make_error_code(std::errc::protocol_error));
            if (owned_value != nullptr)
                request.path = std::move(*owned_value);
            else
                request.path.assign(value);
            state.path_seen = true;
        }
        else if (name == ":scheme")
        {
            if (state.is_trailer || state.scheme_seen)
                return std::unexpected(std::make_error_code(std::errc::protocol_error));
            if (owned_value != nullptr)
                request.scheme = std::move(*owned_value);
            else
                request.scheme.assign(value);
            state.scheme_seen = true;
        }
        else if (name == ":authority")
        {
            if (state.is_trailer || state.authority_seen)
                return std::unexpected(std::make_error_code(std::errc::protocol_error));
            if (owned_value != nullptr)
                request.host = std::move(*owned_value);
            else
                request.host.assign(value);
            state.authority_seen = true;
        }
        else if (name == ":protocol")
        {
            // HTTP/3 does not require a particular ordering among request
            // pseudo fields. Validate the CONNECT relation after the block.
            if (state.is_trailer || !request.protocol.empty() || value.empty())
                return std::unexpected(std::make_error_code(std::errc::protocol_error));
            request.protocol = take_value();
        }
        else if (!name.starts_with(':'))
        {
            auto& target = state.is_trailer ? request.trailers : request.headers;
            target.insert_or_assign(take_name(), take_value());
        }
        else
            return std::unexpected(std::make_error_code(std::errc::protocol_error));
        return {};
    }

    auto consume_request_header(void* context, header_field&& field)
        -> std::expected<void, std::error_code>
    {
        auto& state = *static_cast<request_header_state*>(context);
        return consume_request_header_value(state, field.name, field.value,
            &field.name, &field.value);
    }

    auto consume_request_static_header(void* context, std::string_view name,
        std::string_view value) -> std::expected<void, std::error_code>
    {
        return consume_request_header_value(
            *static_cast<request_header_state*>(context), name, value);
    }

    auto consume_request_static_name(void* context, std::string_view name,
        std::string&& value) -> std::expected<void, std::error_code>
    {
        auto& state = *static_cast<request_header_state*>(context);
        return consume_request_header_value(state, name, value, nullptr, &value);
    }

    auto request_from_frames(qpack_decoder& decoder, byte_view wire,
        stream_id id, std::deque<std::vector<header_field>>& completed_headers,
        header_map* recycled_headers = nullptr,
        header_map* recycled_trailers = nullptr)
        -> std::expected<http3_request, std::error_code>;

    auto decode_header_block(qpack_decoder& decoder, byte_view encoded,
        stream_id id, std::deque<std::vector<header_field>>& completed_headers)
        -> std::expected<std::vector<header_field>, std::error_code>
    {
        // The encoder-stream consumer materializes blocked sections in wire
        // order. Every header-bearing frame, including PUSH_PROMISE, must
        // consume that FIFO before attempting to decode the block again.
        if (completed_headers.empty())
            return decoder.decode(encoded, id);
        auto fields = std::move(completed_headers.front());
        completed_headers.pop_front();
        return fields;
    }

    /// Shared HTTP/3 response header block state transition (RFC 9114 §4.1 /
    /// RFC 9110 §15.2): isolates 1xx informational responses (100/102/103),
    /// captures final status + ordered multi-value headers, and strictly
    /// separates trailing HEADERS frames.
    /// Returns true once final headers (or trailers) are applied, false if the
    /// block was an informational 1xx response that should be skipped.
    template <typename ResponseLike>
    [[maybe_unused]] auto apply_http3_response_header_block(ResponseLike& response,
        std::vector<header_field>& fields,
        bool& final_headers_seen, bool& trailers_seen, bool& status_seen)
        -> std::expected<bool, std::error_code>
    {
        if (trailers_seen)
            return std::unexpected(std::make_error_code(std::errc::protocol_error));
        if (!final_headers_seen)
        {
            int parsed_status = 0;
            bool block_has_status = false;
            for (const auto& field : fields)
            {
                if (field.name == ":status")
                {
                    if (block_has_status)
                        return std::unexpected(std::make_error_code(std::errc::protocol_error));
                    const auto [end, error] = std::from_chars(
                        field.value.data(), field.value.data() + field.value.size(), parsed_status);
                    if (error != std::errc{} || end != field.value.data() + field.value.size() ||
                        parsed_status < 100 || parsed_status > 999)
                        return std::unexpected(std::make_error_code(std::errc::protocol_error));
                    block_has_status = true;
                }
                else if (field.name.starts_with(':'))
                {
                    return std::unexpected(std::make_error_code(std::errc::protocol_error));
                }
            }
            if (!block_has_status)
                return std::unexpected(std::make_error_code(std::errc::protocol_error));
            // 1xx informational responses (except 101) do not terminate header
            // reception and must not leak into final headers.
            if (parsed_status >= 100 && parsed_status < 200 && parsed_status != 101)
                return false;

            response.status = parsed_status;
            status_seen = true;
            for (auto& field : fields)
            {
                if (!field.name.starts_with(':'))
                {
                    if constexpr (requires { response.header_fields; })
                        response.header_fields.push_back(field);
                    response.headers.insert_or_assign(std::move(field.name), std::move(field.value));
                }
            }
            final_headers_seen = true;
            return true;
        }

        // Trailing HEADERS block (after final headers).
        for (auto& field : fields)
        {
            if (field.name.starts_with(':'))
                return std::unexpected(std::make_error_code(std::errc::protocol_error));
            response.trailers.insert_or_assign(std::move(field.name), std::move(field.value));
        }
        trailers_seen = true;
        return true;
    }

    [[maybe_unused]] auto response_from_frames(qpack_decoder& decoder, byte_view wire,
        stream_id id, std::deque<std::vector<header_field>>& completed_headers,
        cnetmod::flat_map<std::uint64_t, http3_request>* promised_pushes = nullptr,
        const std::optional<std::uint64_t>* max_push_id = nullptr,
        channel<std::monostate>* push_promise_progress = nullptr,
        std::size_t max_body_bytes = 0U)
        -> std::expected<http3_response, std::error_code>
    {
        http3_response response;
        response.version = http_version::http_3;
        bool headers_seen{};
        bool trailers_seen{};
        bool status_seen{};
        std::size_t offset{};
        while (offset < wire.size())
        {
            auto decoded = decode_http3_frame(wire.subspan(offset));
            if (!decoded)
                return std::unexpected(decoded.error());
            if (decoded->second == 0U)
                return std::unexpected(std::make_error_code(std::errc::protocol_error));
            offset += decoded->second;
            if (const auto* headers = std::get_if<headers_frame>(&decoded->first))
            {
                auto fields = decode_header_block(decoder,
                    headers->encoded_headers, id, completed_headers);
                if (!fields)
                    return std::unexpected(fields.error());
                const auto applied = apply_http3_response_header_block(
                    response, *fields, headers_seen, trailers_seen, status_seen);
                if (!applied)
                    return std::unexpected(applied.error());
            }
            else if (const auto* data = std::get_if<data_frame>(&decoded->first))
            {
                if (!headers_seen || trailers_seen)
                    return std::unexpected(std::make_error_code(std::errc::protocol_error));
                if (max_body_bytes != 0U &&
                    (data->data.size() > max_body_bytes ||
                        response.body.size() > max_body_bytes - data->data.size()))
                    return std::unexpected(std::make_error_code(std::errc::message_size));
                response.body.append(::utils::conv::to_string_view(data->data));
            }
            else if (const auto* promise = std::get_if<push_promise_frame>(&decoded->first))
            {
                // PUSH_PROMISE is legal only on a client-initiated request
                // stream and only after the client explicitly grants a limit.
                if (!promised_pushes || !max_push_id ||
                    promise->promised_stream_id > **max_push_id ||
                    promised_pushes->contains(promise->promised_stream_id))
                    return std::unexpected(std::make_error_code(std::errc::protocol_error));
                auto fields = decode_header_block(decoder,
                    promise->encoded_headers, id, completed_headers);
                if (!fields)
                    return std::unexpected(fields.error());
                completed_headers.push_back(std::move(*fields));
                const auto placeholder = encode_http3_frame(headers_frame{{}});
                auto request = request_from_frames(decoder,
                    byte_view{placeholder.data(), placeholder.size()}, id,
                    completed_headers);
                if (!request || !request->body.empty() || !request->trailers.empty())
                    return std::unexpected(request ? std::make_error_code(std::errc::protocol_error) : request.error());
                promised_pushes->emplace(promise->promised_stream_id,
                    std::move(*request));
                if (push_promise_progress)
                    (void)push_promise_progress->try_send({});
            }
            else if (const auto* goaway = std::get_if<goaway_frame>(&decoded->first))
            {
                (void)goaway;
                return std::unexpected(std::make_error_code(std::errc::connection_aborted));
            }
        }
        if (!headers_seen || !status_seen)
            return std::unexpected(std::make_error_code(std::errc::protocol_error));
        return response;
    }

    auto request_from_frames_into(qpack_decoder& decoder, byte_view wire,
        stream_id id, std::deque<std::vector<header_field>>& completed_headers,
        http3_request& request) -> std::expected<void, std::error_code>
    {
        request.method = http_method::GET;
        request.path.clear();
        request.scheme.clear();
        request.host.clear();
        request.port = 0U;
        request.protocol.clear();
        request.version = http_version::http_3;
        request.headers.clear();
        request.trailers.clear();
        request.body.clear();
        request.priority = {};
        request.request_stream = id;
        bool headers_seen{};
        bool trailers_seen{};
        bool method_seen{};
        bool scheme_seen{};
        bool path_seen{};
        bool authority_seen{};
        std::size_t offset{};
        while (offset < wire.size())
        {
            const auto b0 = std::to_integer<std::uint8_t>(wire[offset]);
            if ((b0 == 0x01U || b0 == 0x00U) && offset + 2U <= wire.size())
            {
                const auto b1 = std::to_integer<std::uint8_t>(wire[offset + 1U]);
                std::size_t header_len = 0U;
                std::size_t payload_len = 0U;
                if ((b1 & 0xc0U) == 0x00U)
                {
                    header_len = 2U;
                    payload_len = b1;
                }
                else if ((b1 & 0xc0U) == 0x40U && offset + 3U <= wire.size())
                {
                    header_len = 3U;
                    payload_len = (static_cast<std::size_t>(b1 & 0x3fU) << 8U) |
                        std::to_integer<std::uint8_t>(wire[offset + 2U]);
                }
                if (header_len != 0U && offset + header_len + payload_len <= wire.size())
                {
                    const auto payload = wire.subspan(offset + header_len, payload_len);
                    offset += header_len + payload_len;
                    if (b0 == 0x01U)
                    {
                        if (trailers_seen)
                            return std::unexpected(std::make_error_code(std::errc::protocol_error));
                        const auto is_trailer = headers_seen;
                        request_header_state header_state{request, is_trailer,
                            method_seen, scheme_seen, path_seen, authority_seen};
                        std::expected<void, std::error_code> consumed;
                        if (!completed_headers.empty())
                        {
                            auto fields = std::move(completed_headers.front());
                            completed_headers.pop_front();
                            for (auto& field : fields)
                            {
                                consumed = consume_request_header(&header_state, std::move(field));
                                if (!consumed)
                                    break;
                            }
                        }
                        else
                        {
                            consumed = decoder.decode_each(payload,
                                qpack_header_sink{
                                    .context = &header_state,
                                    .consume = consume_request_header,
                                    .consume_static = consume_request_static_header,
                                    .consume_static_name = consume_request_static_name,
                                    .consume_static_name_view = consume_request_static_header,
                                },
                                id);
                        }
                        if (!consumed)
                            return std::unexpected(consumed.error());
                        if (is_trailer)
                            trailers_seen = true;
                        headers_seen = true;
                        continue;
                    }
                    else
                    {
                        if (!headers_seen || trailers_seen)
                            return std::unexpected(std::make_error_code(std::errc::protocol_error));
                        request.body.append(::utils::conv::to_string_view(payload));
                        continue;
                    }
                }
            }
            auto decoded = decode_http3_frame(wire.subspan(offset));
            if (!decoded)
                return std::unexpected(decoded.error());
            offset += decoded->second;
            if (const auto* headers = std::get_if<headers_frame>(&decoded->first))
            {
                if (trailers_seen)
                    return std::unexpected(std::make_error_code(std::errc::protocol_error));
                const auto is_trailer = headers_seen;
                request_header_state header_state{request, is_trailer,
                    method_seen, scheme_seen, path_seen, authority_seen};
                std::expected<void, std::error_code> consumed;
                if (!completed_headers.empty())
                {
                    auto fields = std::move(completed_headers.front());
                    completed_headers.pop_front();
                    for (auto& field : fields)
                    {
                        consumed = consume_request_header(&header_state,
                            std::move(field));
                        if (!consumed)
                            break;
                    }
                }
                else
                {
                    consumed = decoder.decode_each(headers->encoded_headers,
                        qpack_header_sink{
                            .context = &header_state,
                            .consume = consume_request_header,
                            .consume_static = consume_request_static_header,
                            .consume_static_name = consume_request_static_name,
                            .consume_static_name_view = consume_request_static_header,
                        },
                        id);
                }
                if (!consumed)
                    return std::unexpected(consumed.error());
                if (is_trailer)
                    trailers_seen = true;
                headers_seen = true;
            }
            else if (const auto* data = std::get_if<data_frame>(&decoded->first))
            {
                if (!headers_seen || trailers_seen)
                    return std::unexpected(std::make_error_code(std::errc::protocol_error));
                request.body.append(::utils::conv::to_string_view(data->data));
            }
            else if (std::holds_alternative<unknown_frame>(decoded->first))
                continue;
            else
                return std::unexpected(std::make_error_code(std::errc::protocol_error));
        }
        if (!headers_seen || !method_seen || !scheme_seen || !path_seen || !authority_seen || request.host.empty())
            return std::unexpected(std::make_error_code(std::errc::protocol_error));
        if (!request.protocol.empty() && request.method != http_method::CONNECT)
            return std::unexpected(std::make_error_code(std::errc::protocol_error));
        return {};
    }

    auto request_from_frames(qpack_decoder& decoder, byte_view wire,
        stream_id id, std::deque<std::vector<header_field>>& completed_headers,
        header_map* recycled_headers, header_map* recycled_trailers)
        -> std::expected<http3_request, std::error_code>
    {
        http3_request request;
        if (recycled_headers != nullptr)
        {
            request.headers = std::move(*recycled_headers);
            request.headers.clear();
        }
        if (recycled_trailers != nullptr)
        {
            request.trailers = std::move(*recycled_trailers);
            request.trailers.clear();
        }
        if (auto ok = request_from_frames_into(decoder, wire, id, completed_headers, request); !ok)
            return std::unexpected(ok.error());
        return request;
    }

    // Materialize cached fields only when the caller adds per-response fields.
    // Never concatenate complete QPACK sections: their prefixes and dynamic
    // references belong to different encoding contexts.
    auto response_header_fields(const http3_response& response)
        -> std::expected<std::vector<header_field>, std::error_code>
    {
        std::vector<header_field> fields;
        if (response.static_headers)
        {
            if (response.status != response.static_headers->status())
                return std::unexpected(std::make_error_code(std::errc::invalid_argument));
            qpack_decoder decoder;
            auto decoded = decoder.decode(response.static_headers->encoded());
            if (!decoded)
                return std::unexpected(decoded.error());
            fields = std::move(*decoded);
        }
        else
        {
            fields.reserve(response.headers.size() + 2U);
            fields.push_back({":status", std::to_string(response.status)});
        }
        for (const auto& [name, value] : response.headers)
        {
            if (name.starts_with(':') || std::ranges::equal(name, "transfer-encoding", {}, [](unsigned char character)
                                             {
                                                 return static_cast<char>(std::tolower(character));
                                             },
                                             [](unsigned char character)
                                             {
                                                 return static_cast<char>(std::tolower(character));
                                             }))
                continue;
            if (response.static_headers)
            {
                const auto existing = std::ranges::find(fields, name, &header_field::name);
                if (existing != fields.end())
                {
                    existing->value = value;
                    continue;
                }
            }
            fields.push_back({name, value});
        }
        return fields;
    }

    [[maybe_unused]] auto response_frames(qpack_encoder& encoder, const http3_response& response, stream_id id,
        bool suppress_body = false)
        -> std::expected<byte_buffer, std::error_code>
    {
        // Header encoding runs synchronously on the connection's loop, so the
        // field list and the encoded block reuse per-thread storage instead
        // of allocating both for every response.
        thread_local std::vector<header_field> fields_scratch;
        thread_local byte_buffer block_scratch;
        block_scratch.clear();
        if (response.static_headers && response.headers.empty())
        {
            if (response.status != response.static_headers->status())
                return std::unexpected(std::make_error_code(std::errc::invalid_argument));
            block_scratch.append(response.static_headers->encoded());
        }
        else if (!response.static_headers)
        {
            fields_scratch.clear();
            std::array<char, 8> status_text{};
            const auto [status_end, status_error] = std::to_chars(
                status_text.data(), status_text.data() + status_text.size(), response.status);
            if (status_error != std::errc{})
                return std::unexpected(std::make_error_code(std::errc::invalid_argument));
            fields_scratch.push_back({":status",
                std::string{status_text.data(), static_cast<std::size_t>(status_end - status_text.data())}});
            for (const auto& [name, value] : response.headers)
            {
                if (name.starts_with(':') || std::ranges::equal(name, "transfer-encoding", {}, [](unsigned char character)
                                                 {
                                                     return static_cast<char>(std::tolower(character));
                                                 },
                                                 [](unsigned char character)
                                                 {
                                                     return static_cast<char>(std::tolower(character));
                                                 }))
                    continue;
                fields_scratch.push_back({name, value});
            }
            auto encoded = encoder.encode_into(fields_scratch, id, block_scratch);
            if (!encoded)
                return std::unexpected(encoded.error());
        }
        else
        {
            auto fields = response_header_fields(response);
            if (!fields)
                return std::unexpected(fields.error());
            auto encoded = encoder.encode_into(*fields, id, block_scratch);
            if (!encoded)
                return std::unexpected(encoded.error());
        }
        const auto& block = block_scratch;
        const auto body = buffered_response_body(response);
        if (!body)
            return std::unexpected(body.error());
        // Assemble the whole response in one buffer: appending HEADERS/DATA
        // avoids a temporary frame vector that the previous code copied into
        // a second allocation whose reserve then reallocated again.
        byte_buffer result;
        // The extra 24 bytes let QUIC prepend its STREAM frame header in
        // place when the response fits one packet.
        result.reserve(block.size() + 16U + 24U +
            (suppress_body ? 0U : body->size() + 16U));
        append_http3_frame(result,
            static_cast<std::uint64_t>(http3_frame_type::headers), block);
        if (!suppress_body && !body->empty())
        {
            append_varint(static_cast<std::uint64_t>(http3_frame_type::data), result);
            append_varint(static_cast<std::uint64_t>(body->size()), result);
            const auto bytes = ::utils::conv::to_bytes(*body);
            result.insert(result.end(), bytes.begin(), bytes.end());
        }
        if (!response.trailers.empty())
        {
            std::vector<header_field> trailers;
            trailers.reserve(response.trailers.size());
            for (const auto& [name, value] : response.trailers)
            {
                if (name.starts_with(':'))
                    return std::unexpected(std::make_error_code(std::errc::protocol_error));
                trailers.push_back({name, value});
            }
            auto trailer_block = encoder.encode(trailers, id);
            if (!trailer_block)
                return std::unexpected(trailer_block.error());
            auto trailer_frame = encode_http3_frame(headers_frame{*trailer_block});
            result.insert(result.end(), trailer_frame.begin(), trailer_frame.end());
        }
        return result;
    }

    [[maybe_unused]] auto response_headers_frame(qpack_encoder& encoder, const http3_response& response,
        stream_id id) -> std::expected<byte_buffer, std::error_code>
    {
        if (response.static_headers && response.body_source)
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        if (response.static_headers && response.headers.empty())
        {
            if (response.status != response.static_headers->status())
                return std::unexpected(std::make_error_code(std::errc::invalid_argument));
            return encode_http3_frame(headers_frame{response.static_headers->encoded()});
        }
        auto fields = response_header_fields(response);
        if (!fields)
            return std::unexpected(fields.error());
        if (response.body_source && response.body_source->content_length() &&
            response.headers.find("content-length") == response.headers.end())
            fields->push_back({"content-length",
                std::to_string(*response.body_source->content_length())});
        auto block = encoder.encode(*fields, id);
        if (!block)
            return std::unexpected(block.error());
        return encode_http3_frame(headers_frame{*block});
    }

    [[maybe_unused]] auto response_trailers_frame(qpack_encoder& encoder, const http3_response& response,
        stream_id id) -> std::expected<byte_buffer, std::error_code>
    {
        if (response.trailers.empty())
            return byte_buffer{};
        std::vector<header_field> trailers;
        trailers.reserve(response.trailers.size());
        for (const auto& [name, value] : response.trailers)
        {
            if (name.starts_with(':'))
                return std::unexpected(std::make_error_code(std::errc::protocol_error));
            trailers.push_back({name, value});
        }
        auto block = encoder.encode(trailers, id);
        if (!block)
            return std::unexpected(block.error());
        return encode_http3_frame(headers_frame{*block});
    }

    [[maybe_unused]] auto valid_prepared_response(const http3_response& response) noexcept -> bool
    {
        return response.prepared &&
            response.status == response.prepared->status() &&
            response.headers.empty() && !response.static_headers &&
            response.body.empty() && !response.shared_body &&
            !response.body_source && response.trailers.empty() &&
            response.pushes.empty();
    }

    [[maybe_unused]] auto copy_prepared_response(const http3_prepared_response& response,
        bool suppress_body) -> std::vector<std::byte>
    {
        const auto payload = response.payload(suppress_body);
        const auto bytes = std::as_bytes(std::span{payload});
        std::vector<std::byte> encoded;
        // QUIC can prepend the STREAM frame header without reallocating.
        encoded.reserve(bytes.size() + 24U);
        encoded.insert(encoded.end(), bytes.begin(), bytes.end());
        return encoded;
    }

} // namespace

auto validate_peer_uni_stream(quic_connection& connection,
    qpack_decoder& decoder, qpack_encoder& encoder,
    bool& control_seen, bool& settings_seen, bool& encoder_stream_seen,
    bool& decoder_stream_seen, bool& peer_datagram_enabled, bool& peer_connect_protocol_enabled,
    bool& peer_webtransport_enabled, std::optional<std::uint64_t>& peer_max_push_id,
    bool& received_goaway, std::uint64_t& goaway_stream_id,
    std::vector<std::uint64_t>* cancelled_push_ids,
    bool peer_is_server, stream_id id, byte_view bytes,
    cnetmod::flat_map<stream_id, std::uint64_t>& stream_types,
    cnetmod::flat_map<stream_id, std::size_t>& processed_bytes)
    -> std::expected<void, std::error_code>;

namespace {
    auto is_webtransport_session_id(stream_id id) noexcept -> bool
    {
        // An HTTP/3 WebTransport session is always initiated by the client on
        // a bidirectional stream (RFC WebTransport over HTTP/3, section 3).
        return (id & 0x03U) == 0U;
    }
} // namespace

auto validate_peer_uni_stream(quic_connection& connection,
    qpack_decoder& decoder, qpack_encoder& encoder,
    bool& control_seen, bool& settings_seen, bool& encoder_stream_seen,
    bool& decoder_stream_seen, bool& peer_datagram_enabled, bool& peer_connect_protocol_enabled,
    bool& peer_webtransport_enabled, std::optional<std::uint64_t>& peer_max_push_id,
    bool& received_goaway, std::uint64_t& goaway_stream_id,
    std::vector<std::uint64_t>* cancelled_push_ids,
    bool peer_is_server, stream_id id, byte_view bytes,
    cnetmod::flat_map<stream_id, std::uint64_t>& stream_types,
    cnetmod::flat_map<stream_id, std::size_t>& processed_bytes)
    -> std::expected<void, std::error_code>;

struct webtransport_session_state
{
    inline webtransport_session_state(quic_connection& connection, stream_id id) noexcept
        : connection(&connection), session_id(id), streams(64), datagrams(256), closes(1) {}

    quic_connection* connection{};
    stream_id session_id{};
    std::atomic<bool> closed{};
    channel<stream_id> streams;
    channel<std::vector<std::byte>> datagrams;
    channel<webtransport_close_info> closes;
    // All mutation is dispatched through the owning QUIC connection's
    // serialized execution domain.  This is actor-local state, not a
    // cross-thread concurrent container.
    std::unordered_set<stream_id> owned_streams;
};


namespace {
    constexpr std::uint64_t close_webtransport_session_capsule_type = 0x2843U;
    // A CLOSE_WEBTRANSPORT_SESSION capsule is control-plane metadata.  Keep
    // incomplete frame/capsule buffering bounded when a peer never finishes
    // the CONNECT stream.
    constexpr std::size_t max_webtransport_close_buffer_size = 64U * 1024U;

    [[nodiscard]] auto is_valid_utf8(std::string_view text) noexcept -> bool
    {
        for (std::size_t index{}; index < text.size();)
        {
            const auto first = static_cast<unsigned char>(text[index++]);
            if (first <= 0x7FU)
                continue;
            std::size_t continuation_count{};
            std::uint32_t codepoint{};
            if (first >= 0xC2U && first <= 0xDFU)
            {
                continuation_count = 1U;
                codepoint = first & 0x1FU;
            }
            else if (first >= 0xE0U && first <= 0xEFU)
            {
                continuation_count = 2U;
                codepoint = first & 0x0FU;
            }
            else if (first >= 0xF0U && first <= 0xF4U)
            {
                continuation_count = 3U;
                codepoint = first & 0x07U;
            }
            else
                return false;
            if (text.size() - index < continuation_count)
                return false;
            for (std::size_t offset{}; offset < continuation_count; ++offset)
            {
                const auto continuation = static_cast<unsigned char>(text[index++]);
                if ((continuation & 0xC0U) != 0x80U)
                    return false;
                codepoint = (codepoint << 6U) | (continuation & 0x3FU);
            }
            if ((continuation_count == 2U && codepoint < 0x800U) ||
                (continuation_count == 3U && codepoint < 0x10000U) ||
                (codepoint >= 0xD800U && codepoint <= 0xDFFFU) || codepoint > 0x10FFFFU)
                return false;
        }
        return true;
    }

    auto consume_webtransport_close_capsules(quic_connection& connection,
        std::shared_ptr<webtransport_session_state> state) -> task<void>
    {
        std::vector<std::byte> wire;
        std::vector<std::byte> capsules;
        std::array<std::byte, 16384> read_buffer{};
        while (!connection.is_closed() && !state->closed.load())
        {
            const auto received = co_await connection.async_recv(state->session_id,
                mutable_buffer{read_buffer.data(), read_buffer.size()});
            if (!received)
            {
                if (received.error() == std::make_error_code(std::errc::operation_would_block))
                {
                    const auto ready = co_await connection.async_wait_readable(state->session_id);
                    if (ready)
                        continue;
                }
                break;
            }
            if (*received == 0U)
                break;
            if (*received > max_webtransport_close_buffer_size - wire.size())
            {
                state->closed.store(true);
                state->streams.close();
                state->datagrams.close();
                state->closes.close();
                co_return;
            }
            wire.insert(wire.end(), read_buffer.begin(), read_buffer.begin() + *received);
            std::size_t frame_offset{};
            while (frame_offset < wire.size())
            {
                const auto frame = decode_http3_frame(byte_view{wire.data() + frame_offset,
                    wire.size() - frame_offset});
                if (!frame)
                {
                    if (frame.error() == std::make_error_code(std::errc::message_size))
                        break;
                    state->closes.close();
                    co_return;
                }
                frame_offset += frame->second;
                if (const auto* data = std::get_if<data_frame>(&frame->first))
                {
                    if (data->data.size() > max_webtransport_close_buffer_size - capsules.size())
                    {
                        state->closed.store(true);
                        state->streams.close();
                        state->datagrams.close();
                        state->closes.close();
                        co_return;
                    }
                    capsules.insert(capsules.end(), data->data.begin(), data->data.end());
                }
            }
            if (frame_offset != 0U)
                wire.erase(wire.begin(), wire.begin() + static_cast<std::ptrdiff_t>(frame_offset));

            std::size_t capsule_offset{};
            while (capsule_offset < capsules.size())
            {
                const auto type = quic::decode_varint(byte_view{capsules.data() + capsule_offset,
                    capsules.size() - capsule_offset});
                if (!type)
                    break;
                const auto length = quic::decode_varint(byte_view{capsules.data() + capsule_offset + type->second,
                    capsules.size() - capsule_offset - type->second});
                if (!length || capsules.size() - capsule_offset < type->second + length->second + length->first)
                    break;
                const auto payload_offset = capsule_offset + type->second + length->second;
                if (type->first == close_webtransport_session_capsule_type)
                {
                    const auto code = quic::decode_varint(byte_view{capsules.data() + payload_offset,
                        static_cast<std::size_t>(length->first)});
                    if (!code || code->second > length->first)
                    {
                        state->closes.close();
                        co_return;
                    }
                    const auto reason_start = payload_offset + code->second;
                    const auto reason_size = static_cast<std::size_t>(length->first) - code->second;
                    const std::string_view reason{reinterpret_cast<const char*>(capsules.data() + reason_start),
                        reason_size};
                    if (!is_valid_utf8(reason))
                    {
                        state->closed.store(true);
                        state->streams.close();
                        state->datagrams.close();
                        state->closes.close();
                        co_return;
                    }
                    webtransport_close_info close{code->first,
                        std::string(reason)};
                    (void)state->closes.try_send(std::move(close));
                    state->closed.store(true);
                    state->streams.close();
                    state->datagrams.close();
                    co_return;
                }
                capsule_offset = payload_offset + static_cast<std::size_t>(length->first);
            }
            if (capsule_offset != 0U)
                capsules.erase(capsules.begin(), capsules.begin() + static_cast<std::ptrdiff_t>(capsule_offset));
        }
        state->closes.close();
    }
} // namespace

auto validate_peer_uni_stream(quic_connection& connection,
    qpack_decoder& decoder, qpack_encoder& encoder,
    bool& control_seen, bool& settings_seen, bool& encoder_stream_seen,
    bool& decoder_stream_seen, bool& peer_datagram_enabled, bool& peer_connect_protocol_enabled,
    bool& peer_webtransport_enabled, std::optional<std::uint64_t>& peer_max_push_id,
    bool& received_goaway, std::uint64_t& goaway_stream_id,
    std::vector<std::uint64_t>* cancelled_push_ids,
    bool peer_is_server, stream_id id, byte_view bytes,
    cnetmod::flat_map<stream_id, std::uint64_t>& stream_types,
    cnetmod::flat_map<stream_id, std::size_t>& processed_bytes)
    -> std::expected<void, std::error_code>;

namespace {
    [[maybe_unused]] auto make_webtransport_close_capsule(std::uint64_t application_error_code,
        std::string_view reason) -> std::expected<std::vector<std::byte>, std::error_code>
    {
        if (reason.size() > 1024U)
            return std::unexpected(std::make_error_code(std::errc::message_size));
        if (!is_valid_utf8(reason))
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        const auto type = quic::encode_varint(close_webtransport_session_capsule_type);
        const auto code = quic::encode_varint(application_error_code);
        if (!type)
            return std::unexpected(type.error());
        if (!code)
            return std::unexpected(code.error());
        const auto length = quic::encode_varint(code->second + reason.size());
        if (!length)
            return std::unexpected(length.error());
        std::vector<std::byte> capsule;
        capsule.reserve(type->second + length->second + code->second + reason.size());
        capsule.insert(capsule.end(), type->first.begin(), type->first.begin() + type->second);
        capsule.insert(capsule.end(), length->first.begin(), length->first.begin() + length->second);
        capsule.insert(capsule.end(), code->first.begin(), code->first.begin() + code->second);
        for (const auto character : reason)
            capsule.push_back(static_cast<std::byte>(static_cast<unsigned char>(character)));
        return capsule;
    }
} // namespace

auto validate_peer_uni_stream(quic_connection& connection,
    qpack_decoder& decoder, qpack_encoder& encoder,
    bool& control_seen, bool& settings_seen, bool& encoder_stream_seen,
    bool& decoder_stream_seen, bool& peer_datagram_enabled, bool& peer_connect_protocol_enabled,
    bool& peer_webtransport_enabled, std::optional<std::uint64_t>& peer_max_push_id,
    bool& received_goaway, std::uint64_t& goaway_stream_id,
    std::vector<std::uint64_t>* cancelled_push_ids,
    bool peer_is_server, stream_id id, byte_view bytes,
    cnetmod::flat_map<stream_id, std::uint64_t>& stream_types,
    cnetmod::flat_map<stream_id, std::size_t>& processed_bytes)
    -> std::expected<void, std::error_code>;
