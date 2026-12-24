#include "test_framework.hpp"

import std;
import cnetmod.core.address;
import cnetmod.core.buffer;
import cnetmod.core.net_init;
import cnetmod.core.socket;
import cnetmod.coro.generator;
import cnetmod.coro.spawn;
import cnetmod.coro.task;
import cnetmod.executor.async_op;
import cnetmod.io.io_context;
import cnetmod.protocol.mqtt;

TEST(mqtt_parser_drains_many_publish_frames_from_one_buffer) {
    constexpr std::size_t frame_count = 10000;
    std::string wire;
    wire.reserve(frame_count * 64);

    for (std::size_t i = 0; i < frame_count; ++i) {
        wire += cnetmod::mqtt::encode_publish(
            "bench/topic",
            "payload-" + std::to_string(i),
            cnetmod::mqtt::qos::at_most_once,
            false,
            false,
            0,
            cnetmod::mqtt::protocol_version::v3_1_1);
    }

    cnetmod::mqtt::mqtt_parser parser;
    parser.feed(wire);

    for (std::size_t i = 0; i < frame_count; ++i) {
        auto frame = parser.next();
        ASSERT_TRUE(frame.has_value());
        ASSERT_EQ(static_cast<int>(frame->type),
                  static_cast<int>(cnetmod::mqtt::control_packet_type::publish));

        auto msg = cnetmod::mqtt::decode_publish(
            frame->payload,
            frame->flags,
            cnetmod::mqtt::protocol_version::v3_1_1);
        ASSERT_TRUE(msg.has_value());
        ASSERT_EQ(msg->topic, std::string("bench/topic"));
        ASSERT_EQ(msg->payload, "payload-" + std::to_string(i));
    }

    ASSERT_TRUE(!parser.next().has_value());
    ASSERT_EQ(parser.pending(), 0u);
}

TEST(mqtt_versioned_codecs_enforce_their_wire_versions) {
    cnetmod::mqtt::connect_options options{
        .client_id = "versioned-client",
        .version = cnetmod::mqtt::protocol_version::v5,
    };

    cnetmod::mqtt::v3::connect_packet v3_connect{options};
    auto v3_wire = cnetmod::mqtt::v3::encode(v3_connect);
    ASSERT_TRUE(!v3_wire.empty());
    // Fixed header + remaining length + MQTT name length/name = 8 bytes.
    ASSERT_EQ(static_cast<unsigned char>(v3_wire[8]), 4u);

    cnetmod::mqtt::v5::connect_packet v5_connect{options};
    auto v5_wire = cnetmod::mqtt::v5::encode(v5_connect);
    ASSERT_TRUE(!v5_wire.empty());
    ASSERT_EQ(static_cast<unsigned char>(v5_wire[8]), 5u);

    cnetmod::mqtt::v3::publish_packet v3_publish{
        .topic = "v3/topic", .payload = "payload"};
    auto v3_publish_wire = cnetmod::mqtt::v3::encode(v3_publish);
    ASSERT_TRUE(!v3_publish_wire.empty());

    cnetmod::mqtt::v5::publish_packet v5_publish{
        .topic = "v5/topic", .payload = "payload"};
    auto v5_publish_wire = cnetmod::mqtt::v5::encode(v5_publish);
    ASSERT_TRUE(!v5_publish_wire.empty());
}

TEST(mqtt_broker_metrics_initial_snapshot) {
    auto ctx = cnetmod::make_io_context();
    cnetmod::mqtt::broker broker(*ctx);

    auto metrics = broker.metrics();
    ASSERT_EQ(metrics.accepted_connections, 0u);
    ASSERT_EQ(metrics.active_connections, 0u);
    ASSERT_EQ(metrics.routed_messages, 0u);
    ASSERT_EQ(metrics.delivered_messages, 0u);
    ASSERT_EQ(metrics.offline_enqueued_messages, 0u);
    ASSERT_EQ(metrics.write_failures, 0u);
    ASSERT_EQ(metrics.protocol_errors, 0u);
}

TEST(mqtt_security_loads_json_without_publishing_an_invalid_update) {
    cnetmod::mqtt::security_config policy;
    const auto configured = policy.load_json(
        R"({"allow_anonymous":false,"anonymous_user":"guest","users":{
            "node":{"password":"secret","groups":["sensors"]}
        },"rules":[{"topic":"sensors/#","pub":"allow","groups":["sensors"]}]})");
    ASSERT_TRUE(configured.has_value());
    ASSERT_TRUE(policy.authenticate("node", "secret").has_value());
    ASSERT_FALSE(policy.authenticate("node", "wrong").has_value());
    ASSERT_TRUE(policy.authorize_publish("node", "sensors/temp"));
    ASSERT_FALSE(policy.authorize_publish("node", "private/temp"));
    ASSERT_FALSE(policy.authorize_subscribe("node", "sensors/temp"));
    ASSERT_FALSE(policy.authenticate("", "").has_value());

    const auto rejected = policy.load_json(
        R"({"allow_anonymous":true,"users":{"broken":{"groups":[false]}}})");
    ASSERT_FALSE(rejected.has_value());
    ASSERT_FALSE(policy.authenticate("", "").has_value());
    ASSERT_TRUE(policy.authorize_publish("node", "sensors/temp"));
}

TEST(mqtt_persistence_roundtrip_sessions_and_retained) {
    auto dir = std::filesystem::temp_directory_path() /
        ("cnetmod-mqtt-persist-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));

    cnetmod::mqtt::persistence store({
        .data_dir = dir.string(),
        .flush_interval = std::chrono::seconds{1},
    });

    cnetmod::mqtt::session_store sessions;
    auto [session, _] = sessions.create_or_resume(
        "client-a", false, cnetmod::mqtt::protocol_version::v5);
    session.session_expiry_interval = 3600;
    cnetmod::mqtt::subscribe_entry entry;
    entry.topic_filter = "sensors/+/temp";
    entry.max_qos = cnetmod::mqtt::qos::exactly_once;
    entry.subscription_id = 7;
    session.add_subscription(entry);

    cnetmod::mqtt::publish_message offline;
    offline.topic = "sensors/a/temp";
    offline.payload = "21.5";
    offline.qos_value = cnetmod::mqtt::qos::at_least_once;
    namespace mqtt = cnetmod::mqtt;
    const mqtt::properties expected_properties{
        mqtt::mqtt_property::byte_prop(mqtt::property_id::payload_format_indicator, 1),
        mqtt::mqtt_property::u16_prop(mqtt::property_id::topic_alias, 2),
        mqtt::mqtt_property::u32_prop(mqtt::property_id::message_expiry_interval, 30),
        mqtt::mqtt_property::string_prop(mqtt::property_id::content_type, "text/plain"),
        mqtt::mqtt_property::string_pair_prop(mqtt::property_id::user_property, "source", "node-a"),
    };
    offline.props = expected_properties;
    session.enqueue_offline(std::move(offline));

    cnetmod::mqtt::retained_store retained;
    retained.store("status/node-a", cnetmod::mqtt::retained_message{
        .topic = "status/node-a",
        .payload = "online",
        .qos_value = cnetmod::mqtt::qos::at_least_once,
    });

    auto sr = store.save_sessions(sessions);
    ASSERT_TRUE(sr.has_value());
    auto rr = store.save_retained(retained);
    ASSERT_TRUE(rr.has_value());

    auto loaded_sessions = store.load_sessions();
    ASSERT_TRUE(loaded_sessions.has_value());
    auto* loaded = loaded_sessions->find("client-a");
    ASSERT_TRUE(loaded != nullptr);
    ASSERT_EQ(loaded->subscriptions.size(), 1u);
    ASSERT_EQ(loaded->offline_queue.size(), 1u);
    ASSERT_EQ(loaded->offline_queue.front().payload, std::string("21.5"));
    const auto& saved_properties = loaded->offline_queue.front().props;
    ASSERT_EQ(saved_properties.size(), expected_properties.size());
    for (std::size_t i = 0; i < std::min(saved_properties.size(), expected_properties.size()); ++i)
    {
        ASSERT_TRUE(saved_properties[i].id == expected_properties[i].id);
        ASSERT_TRUE(saved_properties[i].value == expected_properties[i].value);
    }

    auto loaded_retained = store.load_retained();
    ASSERT_TRUE(loaded_retained.has_value());
    auto* retained_msg = loaded_retained->find("status/node-a");
    ASSERT_TRUE(retained_msg != nullptr);
    ASSERT_EQ(retained_msg->payload, std::string("online"));

    {
        std::ofstream legacy_file{dir / "sessions.json", std::ios::binary | std::ios::trunc};
        legacy_file << R"([{
            "version":5,"username":"legacy","session_expiry":60,
            "offline_queue":[{"topic":"legacy/topic","qos":1,"payload":"old"}],
            "next_packet_id":7,"inflight_out":[{"packet_id":6,"expected_ack":64,
            "retry_count":3,"msg":{"topic":"legacy/inflight","payload":"pending","qos":1}}],
            "client_id":"legacy-client","clean_session":false,
            "will":{"topic":"legacy/will","message":"offline","qos":1,"retain":true}
        }])";
    }
    auto legacy = store.load_sessions();
    ASSERT_TRUE(legacy.has_value());
    if (legacy)
    {
        const auto* old_session = legacy->find("legacy-client");
        ASSERT_TRUE(old_session != nullptr);
        if (old_session != nullptr)
        {
            ASSERT_EQ(old_session->next_packet_id, 7U);
            ASSERT_EQ(old_session->offline_queue.size(), 1U);
            ASSERT_EQ(old_session->inflight_out.size(), 1U);
            ASSERT_TRUE(old_session->will_msg.has_value());
            if (old_session->will_msg)
                ASSERT_EQ(old_session->will_msg->message, std::string{"offline"});
        }
    }

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST(mqtt_client_messages_async_generator_streams_and_stops_early)
{
    cnetmod::net_init network;
    auto io = cnetmod::make_io_context();
    auto listener = cnetmod::socket::create(
        cnetmod::address_family::ipv4, cnetmod::socket_type::stream);
    ASSERT_TRUE(listener.has_value());
    ASSERT_TRUE(listener->apply_options({.reuse_address = true, .non_blocking = true}).has_value());
    ASSERT_TRUE(listener->bind(
        cnetmod::endpoint{cnetmod::ip_address::from_string("127.0.0.1").value(), 0}).has_value());
    ASSERT_TRUE(listener->listen().has_value());
    const auto port = listener->local_endpoint()->port();

    auto broker = [&]() -> cnetmod::task<void>
    {
        auto accepted = co_await cnetmod::async_accept(*io, *listener);
        if (!accepted)
            co_return;
        std::array<char, 512> buf{};
        (void)co_await cnetmod::async_read(
            *io, *accepted, cnetmod::mutable_buffer{buf.data(), buf.size()});
        // MQTT v3.1.1 CONNACK (0x20, 0x02, 0x00, 0x00) + 3 PUBLISH QoS 0 frames
        std::string wire;
        wire.push_back(static_cast<char>(0x20));
        wire.push_back(static_cast<char>(0x02));
        wire.push_back(static_cast<char>(0x00));
        wire.push_back(static_cast<char>(0x00));
        wire += cnetmod::mqtt::encode_publish("sensors/a", "10",
            cnetmod::mqtt::qos::at_most_once, false, false, 0,
            cnetmod::mqtt::protocol_version::v3_1_1);
        wire += cnetmod::mqtt::encode_publish("sensors/b", "20",
            cnetmod::mqtt::qos::at_most_once, false, false, 0,
            cnetmod::mqtt::protocol_version::v3_1_1);
        wire += cnetmod::mqtt::encode_publish("sensors/c", "30",
            cnetmod::mqtt::qos::at_most_once, false, false, 0,
            cnetmod::mqtt::protocol_version::v3_1_1);
        (void)co_await cnetmod::async_write_all(
            *io, *accepted, cnetmod::const_buffer{wire.data(), wire.size()});
    };

    std::vector<std::string> payloads;
    auto consumer = [&]() -> cnetmod::task<void>
    {
        cnetmod::mqtt::client cli{*io};
        auto stream = cli.messages(16)
            | cnetmod::map([](cnetmod::mqtt::publish_message m) {
                return m.topic + "=" + std::string(
                    reinterpret_cast<const char*>(m.payload.data()), m.payload.size());
            })
            | cnetmod::take(2);

        auto connected = co_await cli.connect({
            .host = "127.0.0.1",
            .port = port,
            .client_id = "gen-test",
            .version = cnetmod::mqtt::protocol_version::v3_1_1,
        });
        ASSERT_TRUE(connected.has_value());
        if (connected)
            payloads = co_await stream.collect();
        cli.close();
        io->stop();
    };

    cnetmod::spawn(*io, broker());
    cnetmod::spawn(*io, consumer());
    io->run();

    ASSERT_EQ(payloads.size(), std::size_t{2});
    ASSERT_EQ(payloads[0], std::string{"sensors/a=10"});
    ASSERT_EQ(payloads[1], std::string{"sensors/b=20"});
}

RUN_TESTS()
