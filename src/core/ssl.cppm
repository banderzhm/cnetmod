module;

#include <cnetmod/config.hpp>

#ifdef CNETMOD_HAS_SSL
    // The interface only exposes opaque SSL/SSL_CTX pointers. Keep the full
    // TLS API and its textual C++ dependencies in implementation units.
    #include <openssl/base.h>
#endif

export module cnetmod.core.ssl;

import std;
import cnetmod.core.buffer;
import cnetmod.core.socket;
import cnetmod.io.io_context;
import cnetmod.coro.task;
import cnetmod.coro.cancel;
import cnetmod.coro.mutex;

namespace cnetmod {

#ifdef CNETMOD_HAS_SSL

// =============================================================================
// OpenSSL Global Initialization (thread-safe, executes once)
// =============================================================================

namespace detail {

    void ssl_global_init() noexcept;

} // namespace detail

// =============================================================================
// ssl_error_category — Map OpenSSL Errors to std::error_code
// =============================================================================

namespace detail {

    class ssl_error_category_impl : public std::error_category
    {
    public:
        auto name() const noexcept -> const char* override;
        auto message(int ev) const -> std::string override;
    };

    auto ssl_category() -> const std::error_category&;

} // namespace detail

/// Get error_code from OpenSSL error stack
export auto make_ssl_error() -> std::error_code;

/// Create error_code from SSL_get_error result
export auto make_ssl_error(int ssl_err) -> std::error_code;

    #ifdef CNETMOD_ENABLE_QUIC
/// Application-owned TLS 1.3 ticket implementation. The callbacks run on the
/// TLS handshake thread and must be safe for every connection sharing this
/// context. `open` returns the authenticated TLS session plaintext together
/// with a stable, server-derived ticket identity. When 0-RTT is offered,
/// `consume_early_data` is called atomically before BoringSSL can accept it.
/// Applications implement key rotation in `seal`/`open`; cnetmod never
/// manufactures or persists ticket keys.
export struct ssl_ticket_open_result
{
    std::vector<std::byte> plaintext;
    std::vector<std::byte> identity;
    std::chrono::steady_clock::time_point early_data_expires_at;
};

export struct ssl_ticket_aead_callbacks
{
    std::size_t max_overhead{64};
    std::function<std::expected<std::vector<std::byte>, std::error_code>(
        std::span<const std::byte>)>
        seal;
    std::function<std::expected<ssl_ticket_open_result, std::error_code>(
        std::span<const std::byte>)>
        open;
    std::function<bool(std::span<const std::byte>,
        std::chrono::steady_clock::time_point)>
        consume_early_data;
};
    #endif

// =============================================================================
// ssl_context — RAII wrapper for SSL_CTX
// =============================================================================

export class ssl_context
{
public:
    ~ssl_context();

    // Non-copyable
    ssl_context(const ssl_context&) = delete;
    auto operator=(const ssl_context&) -> ssl_context& = delete;

    // Movable
    ssl_context(ssl_context&& other) noexcept;
    auto operator=(ssl_context&& other) noexcept -> ssl_context&;

    /// Create TLS client context
    [[nodiscard]] static auto client() -> std::expected<ssl_context, std::error_code>;

    /// Create TLS server context
    [[nodiscard]] static auto server() -> std::expected<ssl_context, std::error_code>;

    /// Create DTLS client context for datagram protocols such as CoAPS.
    [[nodiscard]] static auto dtls_client() -> std::expected<ssl_context, std::error_code>;

    /// Create DTLS server context for datagram protocols such as CoAPS.
    [[nodiscard]] static auto dtls_server() -> std::expected<ssl_context, std::error_code>;

    /// Load certificate file (PEM)
    [[nodiscard]] auto load_cert_file(std::string_view path) -> std::expected<void, std::error_code>;

    /// Load private key file (PEM)
    [[nodiscard]] auto load_key_file(std::string_view path) -> std::expected<void, std::error_code>;

    /// Load CA certificate file
    [[nodiscard]] auto load_ca_file(std::string_view path) -> std::expected<void, std::error_code>;

    /// Load system default CA certificates
    [[nodiscard]] auto set_default_ca() -> std::expected<void, std::error_code>;

    /// Set whether to verify peer certificate
    void set_verify_peer(bool verify) noexcept;

    /// Request Linux kernel TLS transmit offload. With bundled BoringSSL this
    /// explicitly selects TLS 1.2 AES-GCM so record keys can be installed in
    /// the kernel; unsupported platforms retain the normal TLS implementation.
    /// Disabled by default so ordinary contexts continue to negotiate TLS 1.3.
    void set_kernel_tls(bool enabled) noexcept;

    [[nodiscard]] auto kernel_tls_enabled() const noexcept -> bool
    {
        return kernel_tls_enabled_;
    }

    /// Server-side mTLS mode: verify and require a client certificate.
    void set_require_peer_certificate(bool require) noexcept;

    #ifdef CNETMOD_ENABLE_QUIC
    // =========================================================================
    // QUIC Mode Configuration (TLS 1.3 Only)
    // =========================================================================

    /// Create context configured specifically for QUIC client connections
    /// Requires TLS 1.3 only (as per RFC 9001)
    [[nodiscard]] static auto quic_client()
        -> std::expected<ssl_context, std::error_code>;

    /// Create context configured specifically for QUIC server connections
    /// Requires TLS 1.3 only (as per RFC 9001)
    [[nodiscard]] static auto quic_server()
        -> std::expected<ssl_context, std::error_code>;

    /// Explicitly install an application-owned BoringSSL ticket AEAD bridge.
    /// This is opt-in and does not alter a context's default ticket behavior
    /// unless called. A non-empty anti-replay callback is required before a
    /// server may accept 0-RTT with these tickets.
    [[nodiscard]] auto configure_ticket_aead(ssl_ticket_aead_callbacks callbacks)
        -> std::expected<void, std::error_code>;

    // Internal lifetime anchor for the BoringSSL callback bridge.
    struct ticket_aead_state;
    #endif

    // =========================================================================
    // ALPN (Application-Layer Protocol Negotiation)
    // =========================================================================

    /// Configure server-side ALPN protocol selection
    /// @param protos Protocols in server preference order (e.g., {"h2", "http/1.1"})
    void configure_alpn_server(std::initializer_list<std::string_view> protos);

    /// Configure client-side ALPN protocol offers
    /// @param protos Protocols the client supports (e.g., {"h2", "http/1.1"})
    void configure_alpn_client(std::initializer_list<std::string_view> protos);

    /// Get native SSL_CTX pointer
    [[nodiscard]] auto native() const noexcept -> SSL_CTX*
    {
        return ctx_;
    }

private:
    explicit ssl_context(SSL_CTX* ctx) noexcept
        : ctx_(ctx) {}

    /// ALPN server-side selection callback
    static auto alpn_select_cb(
        SSL*, const unsigned char** out, unsigned char* outlen,
        const unsigned char* in, unsigned int inlen,
        void* arg) -> int;

    static auto dtls_generate_cookie(SSL*, unsigned char* cookie,
        unsigned int* cookie_len) -> int;

    static auto dtls_verify_cookie(SSL*, const unsigned char* cookie,
        unsigned int cookie_len) -> int;

    SSL_CTX* ctx_ = nullptr;
    std::vector<unsigned char> alpn_wire_; // Server-side ALPN wire format
    #ifdef CNETMOD_ENABLE_QUIC
    std::shared_ptr<ticket_aead_state> ticket_aead_state_;
    #endif
    bool kernel_tls_enabled_ = false;
};

// =============================================================================
// ssl_stream — Async SSL stream based on Memory BIO
// =============================================================================

export class ssl_stream
{
public:
    /// Construct ssl_stream, bind to existing ssl_context, io_context and socket
    /// Socket must already be connected via async_connect (client) or obtained from async_accept (server)
    ssl_stream(ssl_context& ssl_ctx, io_context& io_ctx, socket& sock);

    ~ssl_stream();

    // Non-copyable
    ssl_stream(const ssl_stream&) = delete;
    auto operator=(const ssl_stream&) -> ssl_stream& = delete;

    // Movable
    ssl_stream(ssl_stream&& other) noexcept;

    /// Set TLS peer identity (must be called before handshake).
    /// DNS names use SNI + hostname verification; IP literals skip SNI and verify IP SAN.
    void set_hostname(std::string_view hostname);

    /// Set to client mode (connect)
    void set_connect_state() noexcept;

    /// Set to server mode (accept)
    void set_accept_state() noexcept;

    // =========================================================================
    // Async operations
    // =========================================================================

    /// Async TLS handshake
    auto async_handshake() -> task<std::expected<void, std::error_code>>;
    /// Cancellable TLS handshake. Cancellation is forwarded to memory-BIO socket I/O.
    auto async_handshake(cancel_token& token) -> task<std::expected<void, std::error_code>>;

    /// Async read decrypted plaintext
    auto async_read(mutable_buffer buf)
        -> task<std::expected<std::size_t, std::error_code>>;
    auto async_read(mutable_buffer buf, cancel_token& token)
        -> task<std::expected<std::size_t, std::error_code>>;

    /// Async write plaintext (SSL encrypts then sends)
    auto async_write(const_buffer buf)
        -> task<std::expected<std::size_t, std::error_code>>;
    auto async_write(const_buffer buf, cancel_token& token)
        -> task<std::expected<std::size_t, std::error_code>>;

    /// Async write all plaintext bytes
    auto async_write_all(const_buffer buf)
        -> task<std::expected<void, std::error_code>>;
    auto async_write_all(const_buffer buf, cancel_token& token)
        -> task<std::expected<void, std::error_code>>;

    /// Encrypt several plaintext buffers and send them with one transport
    /// flush. Every buffer is sealed into the outbound queue before the
    /// socket write, so a header block and a borrowed body need neither a
    /// joining copy nor two writes. The buffers must outlive the task.
    auto async_write_gather(std::span<const const_buffer> buffers,
        cancel_token& token) -> task<std::expected<void, std::error_code>>;

    enum class direct_write_status : std::uint8_t
    {
        fallback,
        completed,
        needs_flush,
    };

    /// Synchronous non-blocking fast path for small TLS records when the
    /// transport BIO is idle and the socket accepts the ciphertext immediately.
    auto try_write_direct(const_buffer buf) noexcept
        -> std::expected<direct_write_status, std::error_code>;

    /// Synchronous non-blocking fast path for a small gather (<= 16 KiB total)
    /// coalesced into a single TLS record and sent immediately.
    auto try_write_gather_direct(std::span<const const_buffer> buffers) noexcept
        -> std::expected<direct_write_status, std::error_code>;

    /// Flush any ciphertext remaining in the outbound memory BIO after a
    /// direct_write_status::needs_flush return.
    auto async_flush(cancel_token& token)
        -> task<std::expected<void, std::error_code>>;

    enum class raw_read_prep : std::uint8_t
    {
        decrypted,  // plaintext written to out, size in out_len
        eof,        // clean TLS EOF
        need_recv,  // raw ciphertext should be recv'd into raw_dst
        fallback,   // use async_read()
    };

    /// Zero-coroutine TLS read step 1: try decrypting pending rbio_ data, or
    /// reserve a 16 KiB slice directly in rbio_ for a single io_uring_prep_recv.
    auto try_decrypt_or_prepare_raw_read(mutable_buffer out,
        std::size_t& out_len, mutable_buffer& raw_dst) noexcept
        -> std::expected<raw_read_prep, std::error_code>;

    /// Zero-coroutine TLS read step 2: commit raw ciphertext bytes read into
    /// raw_dst and immediately attempt SSL_read into out. Returns >0 bytes,
    /// 0 on clean TLS EOF, or std::nullopt if more ciphertext is needed.
    auto commit_raw_read_and_decrypt(std::size_t raw_len,
        mutable_buffer out) noexcept
        -> std::expected<std::optional<std::size_t>, std::error_code>;

    /// Synchronous non-blocking fast path for reading decrypted bytes when
    /// ciphertext is already buffered in rbio_ or immediately readable from
    /// the socket. Returns >0 bytes, 0 on clean TLS EOF, or std::nullopt on
    /// would-block/fallback.
    auto try_read_direct(mutable_buffer buf) noexcept
        -> std::expected<std::optional<std::size_t>, std::error_code>;

    /// Async TLS shutdown
    auto async_shutdown() -> task<std::expected<void, std::error_code>>;
    /**
     * @brief Shuts down TLS with cancellation applied to every transport wait.
     * The token and stream must remain alive until completion. Cancellation
     * leaves socket lifetime management to the caller.
     */
    auto async_shutdown(cancel_token& token) -> task<std::expected<void, std::error_code>>;

    /// Get ALPN-negotiated protocol after handshake
    [[nodiscard]] auto get_alpn_selected() const noexcept -> std::string_view;

    /// True only when the current Linux connection is actually using kTLS TX.
    [[nodiscard]] auto kernel_tls_active() const noexcept -> bool;

    /// Get native SSL pointer
    [[nodiscard]] auto native() const noexcept -> SSL*;

private:
    // =========================================================================
    // BIO flush/fill helper coroutines
    // =========================================================================

    /// Write encrypted data from wbio_ to socket
    auto flush_wbio() -> task<std::expected<void, std::error_code>>;
    template <typename Cancellation>
    auto shutdown_impl(Cancellation cancellation) -> task<std::expected<void, std::error_code>>;
    auto flush_wbio(cancel_token& token) -> task<std::expected<void, std::error_code>>;

    /// Read data from socket and write to rbio_
    auto fill_rbio() -> task<std::expected<void, std::error_code>>;
    auto fill_rbio(cancel_token& token) -> task<std::expected<void, std::error_code>>;

    io_context& io_ctx_;
    socket& sock_;
    SSL* ssl_ = nullptr;
    BIO* rbio_ = nullptr; // Network -> SSL (receive direction)
    BIO* wbio_ = nullptr; // SSL -> Network (send direction)
    // SSL_read and SSL_write may both append post-handshake records to wbio_.
    // Keep the SSL engine and a memory-BIO flush atomic across coroutine
    // suspension so HTTP/2 read/write coroutines cannot invalidate the BIO
    // storage being submitted to the socket.
    async_mutex engine_mutex_;
    bool direct_socket_bio_ = false;
    bool kernel_tls_requested_ = false;
    bool kernel_tls_active_ = false;
};

#endif // CNETMOD_HAS_SSL

} // namespace cnetmod
