module;

// This translation unit only uses BoringSSL's QUIC/TLS primitives.  Do not
// include platform socket headers here: Windows SDK certificate macros (for
// example X509_NAME) collide with BoringSSL's generated stack declarations.

#include <cnetmod/config.hpp>

#ifdef CNETMOD_HAS_SSL
    #ifdef CNETMOD_ENABLE_QUIC

        #include <openssl/aead.h>
        #include <openssl/aes.h>
        #include <openssl/chacha.h>
        #include <openssl/err.h>
        #include <openssl/evp.h>
        #include <openssl/hkdf.h>
        #include <openssl/ssl.h>

    #endif // CNETMOD_ENABLE_QUIC
#endif     // CNETMOD_HAS_SSL

module cnetmod.protocol.quic;

import std;

#ifdef CNETMOD_HAS_SSL
    #ifdef CNETMOD_ENABLE_QUIC

import cnetmod.core.ssl;
import cnetmod.core.buffer;
import :crypto;

namespace cnetmod::quic {

#include "quic_crypto_shared.inc"


// =============================================================================
// Helper: Convert between encryption levels (RFC 9001)
// =============================================================================

inline auto to_ssl_level(encryption_level level) noexcept -> int
{
    switch (level)
    {
    case encryption_level::initial:
        return static_cast<int>(ssl_encryption_initial);
    case encryption_level::early_data:
        return static_cast<int>(ssl_encryption_early_data);
    case encryption_level::handshake:
        return static_cast<int>(ssl_encryption_handshake);
    case encryption_level::application:
        return static_cast<int>(ssl_encryption_application);
    default:
        return static_cast<int>(ssl_encryption_application);
    }
}

inline auto from_ssl_level(int level) noexcept -> encryption_level
{
    switch (level)
    {
    case static_cast<int>(ssl_encryption_initial):
        return encryption_level::initial;
    case static_cast<int>(ssl_encryption_early_data):
        return encryption_level::early_data;
    case static_cast<int>(ssl_encryption_handshake):
        return encryption_level::handshake;
    case static_cast<int>(ssl_encryption_application):
        return encryption_level::application;
    default:
        return encryption_level::application;
    }
}

// =============================================================================
// Detail helpers: varint, cipher traits, key derivation
// =============================================================================


// =============================================================================
// HKDF-Expand-Label (RFC 8446 §7.1)
// =============================================================================

auto quic_tls_session::hkdf_expand_label(
    std::span<const std::uint8_t> secret,
    std::string_view label,
    std::span<const std::uint8_t> context,
    std::size_t output_len,
    const void* digest)
    -> std::vector<std::uint8_t>
{
    // struct {
    //     uint16 length = output_len;
    //     opaque label<7..255>;  // "tls13 " + label
    //     opaque context<0..255>;
    // } HkdfLabel;
    std::vector<std::uint8_t> info;
    info.reserve(2 + 1 + 6 + label.size() + 1 + context.size());

    info.push_back(static_cast<std::uint8_t>(output_len >> 8));
    info.push_back(static_cast<std::uint8_t>(output_len & 0xff));

    const std::size_t full_label_len = 6 + label.size(); // "tls13 " prefix
    info.push_back(static_cast<std::uint8_t>(full_label_len));
    constexpr std::string_view kTls13Prefix = "tls13 ";
    info.insert(info.end(), kTls13Prefix.begin(), kTls13Prefix.end());
    info.insert(info.end(), label.begin(), label.end());

    info.push_back(static_cast<std::uint8_t>(context.size()));
    info.insert(info.end(), context.begin(), context.end());

    std::vector<std::uint8_t> output(output_len);
    const auto* md = static_cast<const EVP_MD*>(digest);
    if (md == nullptr)
    {
        md = EVP_sha256();
    }

    if (HKDF_expand(output.data(), output_len, md,
            secret.data(), secret.size(),
            info.data(), info.size()) != 1)
    {
        output.clear();
    }
    return output;
}

namespace {

    auto make_initial_level_keys(std::span<const std::uint8_t> secret,
        std::string_view label_prefix)
        -> std::expected<quic_level_keys, std::error_code>
    {
        constexpr std::size_t key_length = 16;
        quic_level_keys keys;
        keys.cipher_id = SSL_CIPHER_AES_128_GCM_SHA256;
        keys.aead = EVP_aead_aes_128_gcm();
        keys.digest = EVP_sha256();
        keys.tag_len = 16;
        keys.secret.assign(secret.begin(), secret.end());
        keys.aead_key = quic_tls_session::hkdf_expand_label(
            secret, std::format("{} key", label_prefix), {}, key_length, keys.digest);
        keys.aead_iv = quic_tls_session::hkdf_expand_label(
            secret, std::format("{} iv", label_prefix), {}, 12, keys.digest);
        keys.hp_key = quic_tls_session::hkdf_expand_label(
            secret, std::format("{} hp", label_prefix), {}, key_length, keys.digest);
        if (keys.aead_key.size() != key_length || keys.aead_iv.size() != 12 ||
            keys.hp_key.size() != key_length)
        {
            return std::unexpected(std::make_error_code(std::errc::io_error));
        }
        return keys;
    }

} // namespace

auto derive_initial_keys(quic_version version, const connection_id& destination_cid)
    -> std::expected<quic_initial_keys, std::error_code>
{
    // RFC 9001 §5.2 defines a different salt per QUIC version.  Do not fall
    // back silently: using a v1 salt for another version breaks packet
    // authentication and creates misleading diagnostics.
    if (destination_cid.empty())
    {
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }

    constexpr std::array<std::uint8_t, 20> v1_salt{
        0x38, 0x76, 0x2c, 0xf7, 0xf5, 0x59, 0x34, 0xb3, 0x4d, 0x17,
        0x9a, 0xe6, 0xa4, 0xc8, 0x0c, 0xad, 0xcc, 0xbb, 0x7f, 0x0a};
    constexpr std::array<std::uint8_t, 20> v2_salt{
        0x0d, 0xed, 0xe3, 0xde, 0xf7, 0x00, 0xa6, 0xdb, 0x81, 0x93,
        0x81, 0xbe, 0x6e, 0x26, 0x9d, 0xcb, 0xf9, 0xbd, 0x2e, 0xd9};
    const auto* salt = version == quic_version::v1 ? v1_salt.data()
        : version == quic_version::v2              ? v2_salt.data()
                                                   : nullptr;
    if (salt == nullptr)
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    const auto initial_label = version == quic_version::v2 ? "quicv2" : "quic";
    std::array<std::uint8_t, 32> initial_secret{};
    std::size_t initial_secret_length = initial_secret.size();
    if (HKDF_extract(initial_secret.data(), &initial_secret_length, EVP_sha256(),
            reinterpret_cast<const std::uint8_t*>(destination_cid.data()),
            destination_cid.size(), salt, v1_salt.size()) != 1 ||
        initial_secret_length != initial_secret.size())
    {
        return std::unexpected(std::make_error_code(std::errc::io_error));
    }

    const auto client_secret = quic_tls_session::hkdf_expand_label(
        initial_secret, "client in", {}, initial_secret.size(), EVP_sha256());
    const auto server_secret = quic_tls_session::hkdf_expand_label(
        initial_secret, "server in", {}, initial_secret.size(), EVP_sha256());
    if (client_secret.size() != initial_secret.size() ||
        server_secret.size() != initial_secret.size())
    {
        return std::unexpected(std::make_error_code(std::errc::io_error));
    }

    auto client = make_initial_level_keys(client_secret, initial_label);
    if (!client)
        return std::unexpected(client.error());
    auto server = make_initial_level_keys(server_secret, initial_label);
    if (!server)
        return std::unexpected(server.error());
    return quic_initial_keys{std::move(*client), std::move(*server)};
}

auto make_retry_integrity_tag(quic_version version,
    const connection_id& original_destination_cid,
    std::span<const std::byte> retry_packet_without_tag)
    -> std::expected<std::array<std::byte, 16>, std::error_code>
{
    if (original_destination_cid.empty())
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    constexpr std::array<std::uint8_t, 16> v1_key{
        0xbe, 0x0c, 0x69, 0x0b, 0x9f, 0x66, 0x57, 0x5a,
        0x1d, 0x76, 0x6b, 0x54, 0xe3, 0x68, 0xc8, 0x4e};
    constexpr std::array<std::uint8_t, 12> v1_nonce{
        0x46, 0x15, 0x99, 0xd3, 0x5d, 0x63, 0x2b, 0xf2,
        0x23, 0x98, 0x25, 0xbb};
    constexpr std::array<std::uint8_t, 16> v2_key{
        0x8f, 0xb4, 0xb0, 0x1b, 0x56, 0xac, 0x48, 0xe2,
        0x60, 0xfb, 0xcb, 0xce, 0xad, 0x7c, 0xcc, 0x92};
    constexpr std::array<std::uint8_t, 12> v2_nonce{
        0xd8, 0x69, 0x69, 0xbc, 0x2d, 0x7c, 0x6d, 0x99,
        0x90, 0xef, 0xb0, 0x4a};
    const auto* key = version == quic_version::v1 ? v1_key.data()
        : version == quic_version::v2             ? v2_key.data()
                                                  : nullptr;
    const auto* nonce = version == quic_version::v1 ? v1_nonce.data()
        : version == quic_version::v2               ? v2_nonce.data()
                                                    : nullptr;
    if (key == nullptr || nonce == nullptr)
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));

    std::vector<std::byte> pseudo_packet;
    pseudo_packet.reserve(1 + original_destination_cid.size() + retry_packet_without_tag.size());
    pseudo_packet.push_back(static_cast<std::byte>(original_destination_cid.size()));
    pseudo_packet.insert(pseudo_packet.end(), original_destination_cid.data(),
        original_destination_cid.data() + original_destination_cid.size());
    pseudo_packet.insert(pseudo_packet.end(), retry_packet_without_tag.begin(), retry_packet_without_tag.end());
    EVP_AEAD_CTX context;
    if (EVP_AEAD_CTX_init(&context, EVP_aead_aes_128_gcm(), key, v1_key.size(), 16, nullptr) != 1)
        return std::unexpected(make_ssl_error());
    std::array<std::byte, 16> tag{};
    std::size_t tag_length{};
    const auto ok = EVP_AEAD_CTX_seal(&context,
        reinterpret_cast<std::uint8_t*>(tag.data()), &tag_length, tag.size(), nonce, v1_nonce.size(),
        nullptr, 0, reinterpret_cast<const std::uint8_t*>(pseudo_packet.data()), pseudo_packet.size());
    EVP_AEAD_CTX_cleanup(&context);
    if (ok != 1 || tag_length != tag.size())
        return std::unexpected(make_ssl_error());
    return tag;
}

auto validate_retry_integrity_tag(quic_version version,
    const connection_id& original_destination_cid,
    std::span<const std::byte> retry_packet) -> std::expected<void, std::error_code>
{
    if (retry_packet.size() < 16)
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    auto tag = make_retry_integrity_tag(version, original_destination_cid,
        retry_packet.first(retry_packet.size() - 16));
    if (!tag || CRYPTO_memcmp(tag->data(), retry_packet.data() + retry_packet.size() - 16, tag->size()) != 0)
        return std::unexpected(std::make_error_code(std::errc::permission_denied));
    return {};
}

// =============================================================================
// Secret installation and key derivation (RFC 9001 §5.1)
// =============================================================================

auto quic_tls_session::install_secret(
    encryption_level level,
    std::uint32_t cipher_id,
    std::span<const std::uint8_t> secret,
    bool for_reading) -> bool
{
    const auto idx = level_index(level);
    if (idx >= encryption_level_count)
    {
        return false;
    }

    auto traits = detail::lookup_cipher_traits(cipher_id);
    if (!traits)
    {
        return false; // Unsupported cipher suite
    }

    auto& keys = for_reading ? read_keys_[idx] : write_keys_[idx];
    // A TLS callback may replace an existing level while retrying a
    // handshake. The cached AEAD precomputation belongs to the old immutable
    // key and must never survive that replacement.
    keys.aead_context_cached = nullptr;
    std::atomic_store_explicit(&keys.aead_context,
        std::shared_ptr<quic_aead_context>{}, std::memory_order_release);
    keys.cipher_id = cipher_id;
    keys.aead = traits->aead;
    keys.digest = traits->digest;
    keys.tag_len = traits->tag_len;
    keys.secret.assign(secret.begin(), secret.end());

    // quic_key / quic_iv / quic_hp per RFC 9001 §5.1
    keys.aead_key = hkdf_expand_label(
        secret, "quic key", {}, traits->key_len, traits->digest);
    keys.aead_iv = hkdf_expand_label(
        secret, "quic iv", {}, 12, traits->digest);
    keys.hp_key = hkdf_expand_label(
        secret, "quic hp", {}, traits->key_len, traits->digest);
    const auto installed = keys.aead_key.size() == traits->key_len &&
        keys.aead_iv.size() == 12 &&
        keys.hp_key.size() == traits->key_len;
    if (!installed)
        return false;

    // TLS installs the first 1-RTT generation.  Pre-derive both independent
    // directions now, so a peer key-phase transition never needs to mutate
    // traffic-secret state while parsing an unauthenticated packet.
    if (level == encryption_level::application)
    {
        auto next = derive_next_keys(keys);
        if (!next)
            return false;
        if (for_reading)
            next_read_application_keys_ = std::move(*next);
        else
            next_write_application_keys_ = std::move(*next);
    }
    return true;
}

auto quic_tls_session::derive_next_keys(const quic_level_keys& current)
    -> std::optional<quic_level_keys>
{
    if (!current.valid() || current.digest == nullptr || current.aead == nullptr)
        return std::nullopt;
    auto secret = hkdf_expand_label(current.secret, "quic ku", {},
        current.secret.size(), current.digest);
    if (secret.size() != current.secret.size())
        return std::nullopt;
    quic_level_keys next{};
    next.cipher_id = current.cipher_id;
    next.aead = current.aead;
    next.digest = current.digest;
    next.tag_len = current.tag_len;
    next.secret = std::move(secret);
    const auto traits = detail::lookup_cipher_traits(next.cipher_id);
    if (!traits)
        return std::nullopt;
    next.aead_key = hkdf_expand_label(next.secret, "quic key", {}, traits->key_len, next.digest);
    next.aead_iv = hkdf_expand_label(next.secret, "quic iv", {}, 12, next.digest);
    // RFC 9001 section 6 updates only packet-protection keys and IVs.  Header
    // protection is intentionally stable across key phases; deriving a new
    // HP key makes the peer's key-phase bit and packet number undecodable.
    next.hp_key = current.hp_key;
    if (next.aead_key.size() != traits->key_len || next.aead_iv.size() != 12 ||
        next.hp_key.size() != traits->key_len)
        return std::nullopt;
    return next;
}

// =============================================================================
// BoringSSL SSL_QUIC_METHOD callbacks
// =============================================================================

auto quic_tls_session::cb_set_read_secret(
    SSL* ssl, enum ssl_encryption_level_t level,
    const SSL_CIPHER* cipher,
    const std::uint8_t* secret, std::size_t secret_len) -> int
{
    auto* self = static_cast<quic_tls_session*>(SSL_get_app_data(ssl));
    if (self == nullptr || cipher == nullptr)
    {
        return 0;
    }

    return self->install_secret(
               from_ssl_level(static_cast<int>(level)),
               SSL_CIPHER_get_protocol_id(cipher),
               std::span<const std::uint8_t>(secret, secret_len),
               /*for_reading=*/true)
        ? 1
        : 0;
}

auto quic_tls_session::cb_set_write_secret(
    SSL* ssl, enum ssl_encryption_level_t level,
    const SSL_CIPHER* cipher,
    const std::uint8_t* secret, std::size_t secret_len) -> int
{
    auto* self = static_cast<quic_tls_session*>(SSL_get_app_data(ssl));
    if (self == nullptr || cipher == nullptr)
    {
        return 0;
    }

    return self->install_secret(
               from_ssl_level(static_cast<int>(level)),
               SSL_CIPHER_get_protocol_id(cipher),
               std::span<const std::uint8_t>(secret, secret_len),
               /*for_reading=*/false)
        ? 1
        : 0;
}

auto quic_tls_session::cb_add_handshake_data(
    SSL* ssl, enum ssl_encryption_level_t level,
    const std::uint8_t* data, std::size_t len) -> int
{
    auto* self = static_cast<quic_tls_session*>(SSL_get_app_data(ssl));
    if (self == nullptr)
    {
        return 0;
    }

    const auto idx = level_index(from_ssl_level(static_cast<int>(level)));
    if (idx >= encryption_level_count)
    {
        return 0;
    }

    // Buffer the TLS handshake bytes; the transport packs them into
    // CRYPTO frames via take_handshake_data().
    auto& buffer = self->handshake_send_[idx];
    buffer.insert(
        buffer.end(),
        reinterpret_cast<const std::byte*>(data),
        reinterpret_cast<const std::byte*>(data) + len);

    return 1;
}

auto quic_tls_session::cb_flush_flight(SSL* ssl) -> int
{
    auto* self = static_cast<quic_tls_session*>(SSL_get_app_data(ssl));
    if (self == nullptr)
    {
        return 0;
    }

    // Notify the transport that a complete flight is ready to send.
    self->flush_pending_ = true;
    return 1;
}

auto quic_tls_session::cb_send_alert(
    SSL* ssl, enum ssl_encryption_level_t level, std::uint8_t alert) -> int
{
    auto* self = static_cast<quic_tls_session*>(SSL_get_app_data(ssl));
    if (self == nullptr)
    {
        return 0;
    }

    // Record the alert; the transport converts it into a
    // CONNECTION_CLOSE frame (error = CRYPTO_ERROR + alert).
    self->pending_alert_ =
        std::pair{from_ssl_level(static_cast<int>(level)), alert};
    return 1;
}

auto quic_tls_session::cb_new_session(SSL* ssl, SSL_SESSION* session) -> int
{
    auto* self = static_cast<quic_tls_session*>(SSL_get_app_data(ssl));
    if (self == nullptr || session == nullptr || SSL_SESSION_up_ref(session) != 1)
        return 0;

    // BoringSSL retains ownership of the callback argument unless the
    // callback returns one. Keep our own reference and let the library manage
    // its reference normally. This callback is used for both the initial
    // handshake ticket and any later ticket renewal.
    if (self->latest_resumption_session_ != nullptr)
        SSL_SESSION_free(self->latest_resumption_session_);
    self->latest_resumption_session_ = session;

    return 0;
}

// =============================================================================
// Construction / factories
// =============================================================================

quic_tls_session::quic_tls_session(SSL* ssl)
    : ssl_(ssl)
{
    register_quic_callbacks();
}

quic_tls_session::~quic_tls_session()
{
    if (latest_resumption_session_ != nullptr)
    {
        SSL_SESSION_free(latest_resumption_session_);
        latest_resumption_session_ = nullptr;
    }
    if (ssl_ != nullptr)
    {
        SSL_free(ssl_);
    }
}

void quic_tls_session::register_quic_callbacks()
{
    // Associate this session with the SSL object so the C callbacks can
    // recover it via SSL_get_app_data.
    SSL_set_app_data(ssl_, this);

    // The five mandatory QUIC hooks (RFC 9001 / BoringSSL SSL_QUIC_METHOD).
    static const SSL_QUIC_METHOD quic_method = {
        &quic_tls_session::cb_set_read_secret,
        &quic_tls_session::cb_set_write_secret,
        &quic_tls_session::cb_add_handshake_data,
        &quic_tls_session::cb_flush_flight,
        &quic_tls_session::cb_send_alert,
    };

    SSL_set_quic_method(ssl_, &quic_method);
}

auto quic_tls_session::client(ssl_context& ctx, transport_params params)
    -> std::expected<std::unique_ptr<quic_tls_session>, std::error_code>
{
    // BoringSSL's default SSL_CTX cache mode is server-only. QUIC clients
    // receive TLS 1.3 NewSessionTicket messages after the handshake, so opt
    // into the client cache callback before creating the SSL object.
    SSL_CTX_set_session_cache_mode(ctx.native(), SSL_SESS_CACHE_CLIENT);
    SSL_CTX_sess_set_new_cb(ctx.native(), &quic_tls_session::cb_new_session);
    SSL* ssl = SSL_new(ctx.native());
    if (ssl == nullptr)
    {
        return std::unexpected(make_ssl_error());
    }

    // Set client mode
    SSL_set_connect_state(ssl);

    std::unique_ptr<quic_tls_session> session(new quic_tls_session(ssl));
    session->set_transport_params(std::move(params));

    // Advertise our transport parameters in the ClientHello
    if (!session->install_transport_params())
    {
        return std::unexpected(make_ssl_error());
    }

    // Set SNI server name if available
    if (!session->sent_params_.server_name.empty())
    {
        SSL_set_tlsext_host_name(ssl, session->sent_params_.server_name.c_str());
    }

    return session;
}

auto quic_tls_session::server(ssl_context& ctx, transport_params params)
    -> std::expected<std::unique_ptr<quic_tls_session>, std::error_code>
{
    SSL* ssl = SSL_new(ctx.native());
    if (ssl == nullptr)
    {
        return std::unexpected(make_ssl_error());
    }

    // Set server mode
    SSL_set_accept_state(ssl);

    std::unique_ptr<quic_tls_session> session(new quic_tls_session(ssl));
    session->server_mode_ = true;
    // Do not permit server 0-RTT through the default BoringSSL ticket path.
    // It cannot expose the offered ticket identifier before the acceptance
    // decision, so there is no point at which a replay cache can enforce
    // single use. A ticket callback must own that decision instead.
    SSL_set_early_data_enabled(ssl, 0);
    session->set_transport_params(std::move(params));

    // Advertise our transport parameters in EncryptedExtensions
    if (!session->install_transport_params())
    {
        return std::unexpected(make_ssl_error());
    }

    return session;
}

void quic_tls_session::set_transport_params(transport_params params)
{
    sent_params_ = std::move(params);
}

auto quic_tls_session::configure_retry_transport_parameters(
    connection_id original_destination_cid, connection_id retry_source_cid)
    -> std::expected<void, std::error_code>
{
    if (original_destination_cid.empty() || retry_source_cid.empty())
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    sent_params_.original_destination_connection_id = std::move(original_destination_cid);
    sent_params_.initial_source_connection_id = retry_source_cid;
    sent_params_.retry_source_connection_id = std::move(retry_source_cid);
    if (!install_transport_params())
        return std::unexpected(make_ssl_error());
    return {};
}

auto quic_tls_session::configure_initial_source_connection_id(connection_id cid)
    -> std::expected<void, std::error_code>
{
    if (cid.empty())
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    sent_params_.initial_source_connection_id = std::move(cid);
    if (!install_transport_params())
        return std::unexpected(make_ssl_error());
    return {};
}

auto quic_tls_session::install_transport_params() -> bool
{
    auto encoded = encode_transport_params();
    if (!encoded)
    {
        return false;
    }

    return SSL_set_quic_transport_params(
               ssl_,
               reinterpret_cast<const std::uint8_t*>(encoded->data()),
               encoded->size()) == 1;
}

void quic_tls_session::consume_peer_transport_params()
{
    const std::uint8_t* params = nullptr;
    std::size_t params_len = 0;
    SSL_get_peer_quic_transport_params(ssl_, &params, &params_len);

    if (params != nullptr && params_len > 0)
    {
        // RFC 9000 defaults for parameters omitted by the peer.  In
        // particular, every initial flow-control and stream-count limit is
        // zero, not this endpoint's local configuration default.
        received_params_ = {};
        received_params_.initial_max_data = 0;
        received_params_.initial_max_stream_data_bidi_local = 0;
        received_params_.initial_max_stream_data_bidi_remote = 0;
        received_params_.initial_max_stream_data_uni = 0;
        received_params_.initial_max_streams_bidi = 0;
        received_params_.initial_max_streams_uni = 0;
        received_params_.max_udp_payload_size = 65527;
        received_params_.ack_delay_exponent = 3;
        received_params_.max_ack_delay = std::chrono::milliseconds(25);
        received_params_.active_connection_id_limit = 2;
        auto decoded = decode_transport_params(std::span<const std::byte>(
            reinterpret_cast<const std::byte*>(params), params_len));
        if (!decoded)
            transport_params_error_ = decoded.error();
    }
}

// =============================================================================
// Handshake state machine
// =============================================================================

auto quic_tls_session::do_handshake()
    -> std::expected<handshake_result, std::error_code>
{
    ERR_clear_error();
    const int ret = SSL_do_handshake(ssl_);

    if (ret == 1)
    {
        // Handshake complete: parse the peer's transport parameters.
        consume_peer_transport_params();
        if (transport_params_error_)
            return std::unexpected(*transport_params_error_);
        return handshake_result::complete;
    }

    const int err = SSL_get_error(ssl_, ret);
    switch (err)
    {
    case SSL_ERROR_WANT_READ:
        // Need more CRYPTO data from the peer.
        return handshake_result::want_read;

    case SSL_ERROR_WANT_WRITE:
        // Outbound flight needs to be flushed to the transport.
        return handshake_result::want_write;

    case SSL_ERROR_WANT_CERTIFICATE_VERIFY:
    case SSL_ERROR_PENDING_CERTIFICATE:
        // Certificate lazily produced; treat as needing a re-drive.
        return handshake_result::want_read;

    case SSL_ERROR_EARLY_DATA_REJECTED:
        early_data_rejected_ = true;
        return handshake_result::early_data_rejected;

    default:
        return std::unexpected(make_ssl_error(err));
    }
}

auto quic_tls_session::process_post_handshake()
    -> std::expected<void, std::error_code>
{
    ERR_clear_error();
    if (SSL_process_quic_post_handshake(ssl_) == 1)
    {
        return {};
    }
    return std::unexpected(make_ssl_error());
}

auto quic_tls_session::set_resumption_ticket(const session_ticket& ticket)
    -> std::expected<void, std::error_code>
{
    if (ticket.empty())
    {
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }

    SSL_SESSION* session = SSL_SESSION_from_bytes(
        reinterpret_cast<const std::uint8_t*>(ticket.serialized.data()),
        ticket.serialized.size(), SSL_get_SSL_CTX(ssl_));
    if (session == nullptr)
    {
        return std::unexpected(make_ssl_error());
    }

    const int result = SSL_set_session(ssl_, session);
    SSL_SESSION_free(session);
    if (result != 1)
    {
        return std::unexpected(make_ssl_error());
    }
    return {};
}

early_data_replay_cache::early_data_replay_cache(std::size_t capacity)
    : capacity_(capacity), entries_(capacity)
{
}

auto early_data_replay_cache::key(std::span<const std::byte> ticket_id)
    -> std::string
{
    return {reinterpret_cast<const char*>(ticket_id.data()), ticket_id.size()};
}

auto early_data_replay_cache::consume(std::span<const std::byte> ticket_id,
    std::chrono::steady_clock::time_point expires_at) -> bool
{
    const auto now = std::chrono::steady_clock::now();
    if (ticket_id.empty() || capacity_ == 0 || expires_at <= now)
        return false;

    purge_expired(now);
    const auto ticket_key = key(ticket_id);
    if (const auto existing = entries_.find(ticket_key))
    {
        if (existing->expires_at > now)
            return false;
        // An expired entry must be retired before this ticket can be consumed
        // again. If another thread wins either CAS, try_emplace below still
        // preserves the single-use invariant.
        (void)entries_.erase(ticket_key);
    }

    if (entries_.size() >= capacity_)
    {
        // Preserve bounded-cache behaviour without a global lock. The scan
        // selects immutable snapshots; only the final slot CAS retires the
        // selected oldest entry.
        (void)entries_.erase_min_by([](const auto&, const entry& left,
                                        const auto&, const entry& right)
            {
                return left.expires_at < right.expires_at;
            });
    }
    return entries_.try_emplace_bounded(ticket_key, entry{expires_at}, capacity_);
}

void early_data_replay_cache::purge_expired(
    std::chrono::steady_clock::time_point now)
{
    (void)entries_.erase_if([now](const auto&, const entry& item)
        {
            return item.expires_at <= now;
        });
}

auto configure_server_early_data_tickets(ssl_context& context,
    const server_early_data_ticket_callbacks& callbacks)
    -> std::expected<void, std::error_code>
{
    if (!callbacks.seal || !callbacks.open || !callbacks.replay_cache)
    {
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }

    ssl_ticket_aead_callbacks tls_callbacks;
    tls_callbacks.max_overhead = callbacks.max_overhead;
    tls_callbacks.seal = callbacks.seal;
    tls_callbacks.open = [open = callbacks.open](std::span<const std::byte> ciphertext)
        -> std::expected<ssl_ticket_open_result, std::error_code>
    {
        auto opened = open(ciphertext);
        if (!opened)
            return std::unexpected(opened.error());
        return ssl_ticket_open_result{
            .plaintext = std::move(opened->plaintext),
            .identity = std::move(opened->identity),
            .early_data_expires_at = opened->early_data_expires_at,
        };
    };
    const auto replay_cache = callbacks.replay_cache;
    tls_callbacks.consume_early_data = [replay_cache](
                                           std::span<const std::byte> identity,
                                           std::chrono::steady_clock::time_point expires_at)
    {
        return replay_cache->consume(identity, expires_at);
    };
    return context.configure_ticket_aead(std::move(tls_callbacks));
}

auto early_data_replay_cache::size() const -> std::size_t
{
    return entries_.size();
}

auto quic_tls_session::take_resumption_ticket()
    -> std::expected<session_ticket, std::error_code>
{
    SSL_SESSION* session = latest_resumption_session_;
    if (session != nullptr)
    {
        if (SSL_SESSION_up_ref(session) != 1)
            return std::unexpected(make_ssl_error());
    }
    else
    {
        // Keep the established-session fallback for TLS providers that do not
        // expose post-handshake tickets through a callback.
        session = SSL_get1_session(ssl_);
    }
    if (session == nullptr)
    {
        return std::unexpected(make_ssl_error());
    }

    if (SSL_SESSION_has_ticket(session) != 1)
    {
        SSL_SESSION_free(session);
        return std::unexpected(std::make_error_code(std::errc::resource_unavailable_try_again));
    }

    std::uint8_t* bytes = nullptr;
    std::size_t length = 0;
    const int result = SSL_SESSION_to_bytes(session, &bytes, &length);
    SSL_SESSION_free(session);
    if (result != 1 || bytes == nullptr || length == 0)
    {
        if (bytes != nullptr)
        {
            OPENSSL_free(bytes);
        }
        return std::unexpected(make_ssl_error());
    }

    session_ticket ticket;
    ticket.serialized.assign(reinterpret_cast<std::byte*>(bytes),
        reinterpret_cast<std::byte*>(bytes) + length);
    OPENSSL_free(bytes);
    return ticket;
}

void quic_tls_session::enable_early_data(bool enabled) noexcept
{
    if (server_mode_)
    {
        SSL_set_early_data_enabled(ssl_, 0);
        early_data_enabled_ = false;
        return;
    }
    SSL_set_early_data_enabled(ssl_, enabled ? 1 : 0);
    early_data_enabled_ = enabled;
}

auto quic_tls_session::enable_server_early_data()
    -> std::expected<void, std::error_code>
{
    if (!server_mode_)
        return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));

    // The connection constructor reaches here only after it has installed a
    // ticket AEAD bridge with a shared cache and a non-empty QUIC context.
    SSL_set_early_data_enabled(ssl_, 1);
    early_data_enabled_ = true;
    server_early_data_authorized_ = true;
    return {};
}

auto quic_tls_session::set_early_data_context(std::span<const std::byte> context)
    -> std::expected<void, std::error_code>
{
    if (context.empty() || SSL_set_quic_early_data_context(ssl_, reinterpret_cast<const std::uint8_t*>(context.data()), context.size()) != 1)
    {
        return std::unexpected(context.empty()
                ? std::make_error_code(std::errc::invalid_argument)
                : make_ssl_error());
    }
    return {};
}

auto quic_tls_session::early_data_accepted() const noexcept -> bool
{
    return SSL_early_data_accepted(ssl_) == 1;
}

auto quic_tls_session::early_data_status() const noexcept -> early_data_state
{
    if (!early_data_enabled_)
        return early_data_state::disabled;
    if (early_data_accepted())
        return early_data_state::accepted;
    if (early_data_rejected_ ||
        SSL_get_early_data_reason(ssl_) != ssl_early_data_unknown)
    {
        return early_data_state::rejected;
    }
    return early_data_state::pending;
}

auto quic_tls_session::early_data_reason() const noexcept -> int
{
    return static_cast<int>(SSL_get_early_data_reason(ssl_));
}

auto quic_tls_session::reset_after_early_data_rejection()
    -> std::expected<void, std::error_code>
{
    if (!early_data_rejected_ &&
        SSL_get_early_data_reason(ssl_) == ssl_early_data_unknown)
    {
        return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));
    }
    SSL_reset_early_data_reject(ssl_);
    early_data_rejected_ = false;
    return {};
}

auto quic_tls_session::provide_quic_data(
    encryption_level level,
    std::span<const std::byte> data)
    -> std::expected<void, std::error_code>
{
    const auto ssl_level =
        static_cast<enum ssl_encryption_level_t>(to_ssl_level(level));

    // Enforce the per-level flight limit to bound buffering (RFC 9000 §7.5)
    const std::size_t max_len =
        SSL_quic_max_handshake_flight_len(ssl_, ssl_level);
    if (data.size() > max_len)
    {
        return std::unexpected(
            std::make_error_code(std::errc::message_size));
    }

    ERR_clear_error();
    if (SSL_provide_quic_data(
            ssl_, ssl_level,
            reinterpret_cast<const std::uint8_t*>(data.data()),
            data.size()) != 1)
    {
        return std::unexpected(make_ssl_error());
    }

    return {};
}

auto quic_tls_session::extract_plaintext(
    encryption_level level,
    mutable_buffer buf)
    -> std::expected<std::size_t, std::error_code>
{
    // In QUIC mode SSL_read/SSL_write are prohibited; application data
    // never traverses the TLS record layer. Nothing to extract.
    std::ignore = level;
    std::ignore = buf;
    return std::size_t{0};
}

auto quic_tls_session::is_handshake_complete() const noexcept -> bool
{
    return SSL_is_init_finished(ssl_);
}

auto quic_tls_session::current_encryption_level() const noexcept
    -> encryption_level
{
    return from_ssl_level(static_cast<int>(SSL_quic_read_level(ssl_)));
}

// =============================================================================
// Outbound handshake data / alerts
// =============================================================================

auto quic_tls_session::take_handshake_data(encryption_level level)
    -> std::vector<std::byte>
{
    const auto idx = level_index(level);
    if (idx >= encryption_level_count)
    {
        return {};
    }

    auto data = std::move(handshake_send_[idx]);
    handshake_send_[idx].clear();
    return data;
}

auto quic_tls_session::has_pending_handshake_data() const noexcept -> bool
{
    for (const auto& buffer : handshake_send_)
    {
        if (!buffer.empty())
        {
            return true;
        }
    }
    return false;
}

auto quic_tls_session::has_pending_handshake_data(encryption_level level) const noexcept -> bool
{
    const auto idx = level_index(level);
    return idx < handshake_send_.size() && !handshake_send_[idx].empty();
}

auto quic_tls_session::handshake_flush_pending() noexcept -> bool
{
    const bool pending = flush_pending_;
    flush_pending_ = false;
    return pending;
}

auto quic_tls_session::pending_alert() const noexcept
    -> std::optional<std::pair<encryption_level, std::uint8_t>>
{
    return pending_alert_;
}

void quic_tls_session::consume_alert() noexcept
{
    pending_alert_.reset();
}

// =============================================================================
// Secret / key accessors
// =============================================================================

auto quic_tls_session::read_secret(encryption_level level)
    -> std::optional<std::vector<std::byte>>
{
    const auto& keys = read_keys_[level_index(level)];
    if (!keys.valid())
    {
        return std::nullopt;
    }

    std::vector<std::byte> out(keys.secret.size());
    std::memcpy(out.data(), keys.secret.data(), keys.secret.size());
    return out;
}

auto quic_tls_session::write_secret(encryption_level level)
    -> std::optional<std::vector<std::byte>>
{
    const auto& keys = write_keys_[level_index(level)];
    if (!keys.valid())
    {
        return std::nullopt;
    }

    std::vector<std::byte> out(keys.secret.size());
    std::memcpy(out.data(), keys.secret.data(), keys.secret.size());
    return out;
}

auto quic_tls_session::read_keys(encryption_level level) const noexcept
    -> const quic_level_keys*
{
    const auto& keys = read_keys_[level_index(level)];
    return keys.valid() ? &keys : nullptr;
}

auto quic_tls_session::write_keys(encryption_level level) const noexcept
    -> const quic_level_keys*
{
    const auto& keys = write_keys_[level_index(level)];
    return keys.valid() ? &keys : nullptr;
}

void quic_tls_session::discard_keys(encryption_level level) noexcept
{
    if (level == encryption_level::application)
        return;
    const auto index = level_index(level);
    read_keys_[index] = {};
    write_keys_[index] = {};
    handshake_send_[index].clear();
}

auto quic_tls_session::initiate_key_update()
    -> std::expected<void, std::error_code>
{
    const auto index = level_index(encryption_level::application);
    if (!write_keys_[index].valid() || !next_write_application_keys_)
        return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));

    write_keys_[index] = std::move(*next_write_application_keys_);
    auto next = derive_next_keys(write_keys_[index]);
    if (!next)
        return std::unexpected(std::make_error_code(std::errc::protocol_error));
    next_write_application_keys_ = std::move(*next);
    write_application_key_phase_ = !write_application_key_phase_;
    return {};
}

auto quic_tls_session::application_write_key_phase() const noexcept -> bool
{
    return write_application_key_phase_;
}

auto quic_tls_session::application_read_key_candidates() const
    -> application_read_key_candidate_list
{
    application_read_key_candidate_list candidates{};
    const auto index = level_index(encryption_level::application);
    if (read_keys_[index].valid())
        candidates.entries[candidates.size++] = {&read_keys_[index], read_application_key_phase_,
            application_read_key_kind::current};
    if (next_read_application_keys_)
        candidates.entries[candidates.size++] = {std::addressof(*next_read_application_keys_), !read_application_key_phase_,
            application_read_key_kind::next};
    if (previous_read_application_keys_)
        candidates.entries[candidates.size++] = {std::addressof(*previous_read_application_keys_), !read_application_key_phase_,
            application_read_key_kind::previous};
    return candidates;
}

void quic_tls_session::confirm_application_read_key(application_read_key_kind kind)
{
    if (kind != application_read_key_kind::next || !next_read_application_keys_)
        return;
    const auto index = level_index(encryption_level::application);
    previous_read_application_keys_ = std::move(read_keys_[index]);
    previous_read_key_since_ = std::chrono::steady_clock::now();
    read_keys_[index] = std::move(*next_read_application_keys_);
    next_read_application_keys_ = derive_next_keys(read_keys_[index]);
    read_application_key_phase_ = !read_application_key_phase_;
}

void quic_tls_session::discard_expired_application_read_keys(
    std::chrono::steady_clock::time_point now,
    std::chrono::steady_clock::duration retention) noexcept
{
    if (previous_read_key_since_ && now - *previous_read_key_since_ >= retention)
    {
        previous_read_application_keys_.reset();
        previous_read_key_since_.reset();
    }
}

auto quic_tls_session::application_read_key_phase() const noexcept -> bool
{
    return read_application_key_phase_;
}

auto quic_tls_session::received_transport_params() const noexcept
    -> const transport_params&
{
    return received_params_;
}

auto quic_tls_session::get_server_name() const noexcept -> std::string_view
{
    return sent_params_.server_name;
}

auto quic_tls_session::get_alpn_selected() const noexcept -> std::string_view
{
    const unsigned char* data = nullptr;
    unsigned int len = 0;
    SSL_get0_alpn_selected(ssl_, &data, &len);
    return {reinterpret_cast<const char*>(data), static_cast<std::size_t>(len)};
}


} // namespace cnetmod::quic

    #endif // CNETMOD_ENABLE_QUIC
#endif // CNETMOD_HAS_SSL
