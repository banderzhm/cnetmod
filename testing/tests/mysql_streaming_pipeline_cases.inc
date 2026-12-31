namespace {

auto make_mysql_test_packet(std::uint8_t seq, std::span<const std::uint8_t> payload)
    -> std::vector<std::uint8_t>
{
    std::vector<std::uint8_t> pkt(4U + payload.size());
    pkt[0] = static_cast<std::uint8_t>(payload.size() & 0xFFU);
    pkt[1] = static_cast<std::uint8_t>((payload.size() >> 8U) & 0xFFU);
    pkt[2] = static_cast<std::uint8_t>((payload.size() >> 16U) & 0xFFU);
    pkt[3] = seq;
    if (!payload.empty())
        std::copy(payload.begin(), payload.end(), pkt.begin() + 4U);
    return pkt;
}

auto append_mysql_lenenc_str(std::vector<std::uint8_t>& out, std::string_view s) -> void
{
    out.push_back(static_cast<std::uint8_t>(s.size()));
    out.insert(out.end(), s.begin(), s.end());
}

auto build_mysql_two_col_resultset(std::string_view id_val,
    std::optional<std::string_view> name_val) -> std::vector<std::uint8_t>
{
    std::vector<std::uint8_t> wire;
    auto append_pkt = [&](std::uint8_t seq, std::span<const std::uint8_t> payload)
    {
        auto p = make_mysql_test_packet(seq, payload);
        wire.insert(wire.end(), p.begin(), p.end());
    };

    // Column count = 2
    const std::array<std::uint8_t, 1> col_count{2};
    append_pkt(1, col_count);

    // Minimal column definition packets (consumed by execute_raw without allocation)
    const std::array<std::uint8_t, 4> col_stub{3, 'd', 'e', 'f'};
    append_pkt(2, col_stub);
    append_pkt(3, col_stub);

    // EOF after column definitions (server greeting does not advertise DEPRECATE_EOF)
    const std::array<std::uint8_t, 5> eof_pkt{0xFE, 0, 0, 2, 0};
    append_pkt(4, eof_pkt);

    // Text row packet: [id_val, name_val or NULL(0xFB)]
    std::vector<std::uint8_t> row;
    append_mysql_lenenc_str(row, id_val);
    if (name_val)
        append_mysql_lenenc_str(row, *name_val);
    else
        row.push_back(0xFB);
    append_pkt(5, row);

    // EOF terminating rows
    append_pkt(6, eof_pkt);
    return wire;
}

} // namespace

TEST(mysql_execute_each_and_execute_batch_stream_rows_zero_copy)
{
    cnetmod::net_init network;
    auto io = cnetmod::make_io_context();
    auto listener = cnetmod::socket::create(
        cnetmod::address_family::ipv4, cnetmod::socket_type::stream);
    ASSERT_TRUE(listener.has_value());
    ASSERT_TRUE(listener->bind({cnetmod::ipv4_address::loopback(), 0}).has_value());
    ASSERT_TRUE(listener->listen().has_value());
    auto endpoint = listener->local_endpoint();
    ASSERT_TRUE(endpoint.has_value());

    unsigned completed{};
    const auto finish = [&]
    {
        if (++completed == 2U)
            io->stop();
    };

    auto server = [&]() -> cnetmod::task<void>
    {
        auto peer = co_await cnetmod::async_accept(*io, *listener);
        ASSERT_TRUE(peer.has_value());
        if (!peer)
            co_return;

        // Send handshake greeting
        std::vector<std::uint8_t> greeting{10, '8', '.', '0', 0,
            1, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 0,
            0, 2, 45, 2, 0, 0, 0, 0};
        greeting.resize(greeting.size() + 10, 0);
        auto g_pkt = make_mysql_test_packet(0, greeting);
        ASSERT_TRUE((co_await cnetmod::async_write_all(*io, *peer,
            cnetmod::const_buffer{g_pkt.data(), g_pkt.size()})).has_value());

        // Read auth packet and reply OK
        ASSERT_FALSE((co_await read_mysql_test_packet(*io, *peer)).empty());
        const std::array<std::uint8_t, 7> ok_payload{0, 0, 0, 2, 0, 0, 0};
        auto ok_pkt = make_mysql_test_packet(2, ok_payload);
        ASSERT_TRUE((co_await cnetmod::async_write_all(*io, *peer,
            cnetmod::const_buffer{ok_pkt.data(), ok_pkt.size()})).has_value());

        // 1. Single execute_each query -> returns (42, NULL)
        {
            std::uint8_t seq = 99;
            auto cmd = co_await read_mysql_test_packet(*io, *peer, 65536, &seq);
            ASSERT_EQ(seq, std::uint8_t{0});
            ASSERT_FALSE(cmd.empty());
            ASSERT_EQ(cmd[0], std::uint8_t{3}); // COM_QUERY
            auto rs = build_mysql_two_col_resultset("42", std::nullopt);
            ASSERT_TRUE((co_await cnetmod::async_write_all(*io, *peer,
                cnetmod::const_buffer{rs.data(), rs.size()})).has_value());
        }

        // 2. Pipelined execute_batch of 3 queries -> each has seq == 0
        for (int i = 0; i < 3; ++i)
        {
            std::uint8_t seq = 99;
            auto cmd = co_await read_mysql_test_packet(*io, *peer, 65536, &seq);
            ASSERT_EQ(seq, std::uint8_t{0});
            ASSERT_FALSE(cmd.empty());
            ASSERT_EQ(cmd[0], std::uint8_t{3});
            const std::string id_str = std::to_string(100 + i);
            const std::string name_str = "row_" + std::to_string(i);
            auto rs = build_mysql_two_col_resultset(id_str, name_str);
            ASSERT_TRUE((co_await cnetmod::async_write_all(*io, *peer,
                cnetmod::const_buffer{rs.data(), rs.size()})).has_value());
        }

        finish();
    };

    auto client = [&]() -> cnetmod::task<void>
    {
        cnetmod::mysql::client conn{*io};
        auto ready = co_await conn.connect(
            {.host = "127.0.0.1", .port = endpoint->port(), .username = "test"});
        ASSERT_TRUE(ready.ok());

        // 1. Verify execute_each zero-copy row & NULL handling
        std::string observed_id;
        bool observed_null = false;
        int row_count = 0;
        auto rs1 = co_await conn.execute_each("SELECT 42, NULL",
            [&](cnetmod::mysql::raw_row_view row)
            {
                ++row_count;
                ASSERT_EQ(row.size(), std::size_t{2});
                ASSERT_TRUE(row[0].has_value());
                observed_id = std::string{*row[0]};
                observed_null = !row[1].has_value();
            });
        ASSERT_TRUE(rs1.ok());
        ASSERT_EQ(row_count, 1);
        ASSERT_EQ(observed_id, std::string{"42"});
        ASSERT_TRUE(observed_null);

        // 2. Verify single-write execute_batch with per-query zero-copy sinks
        std::array<std::string, 3> sqls{"SELECT 100", "SELECT 101", "SELECT 102"};
        std::array<std::string, 3> got_names{};
        std::array<cnetmod::mysql::raw_row_sink, 3> sinks{};
        for (std::size_t i = 0; i < 3; ++i)
        {
            sinks[i] = {
                [](void* p, cnetmod::mysql::raw_row_view row)
                {
                    if (row.size() >= 2U && row[1].has_value())
                        *static_cast<std::string*>(p) = std::string{*row[1]};
                },
                &got_names[i]};
        }
        auto batch_res = co_await conn.execute_batch(sqls, sinks);
        ASSERT_EQ(batch_res.size(), std::size_t{3});
        for (std::size_t i = 0; i < 3; ++i)
        {
            ASSERT_TRUE(batch_res[i].ok());
            ASSERT_EQ(got_names[i], "row_" + std::to_string(i));
        }

        conn.close();
        finish();
    };

    cnetmod::spawn(*io, server());
    cnetmod::spawn(*io, client());
    io->run();
}
