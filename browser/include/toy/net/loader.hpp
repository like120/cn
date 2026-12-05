// Phase 7 / 10.1 — Resource loader: sandboxed file:// and HTTP/1.1 GET over
// plain TCP (http://) or TLS 1.2+ via system OpenSSL (https://).
//
// Security & robustness boundaries:
//   * file:// paths are canonicalized and confined to `file_sandbox_root` (no `..`
//     or symlink escape; NUL bytes rejected; directory URLs resolve index.html).
//   * 30x redirects capped at `max_redirects` (default 5) with loop detection;
//     redirects may ONLY target http:// or https:// (never file:// — prevents local
//     file theft via malicious 302; unknown schemes blocked cleanly).
//   * HTTPS always verifies the peer chain against the OS trust store (plus
//     optional `ca_file` for private PKI) AND checks hostname / IP SANs + sends SNI.
//     Certificate validation can never be disabled.
//   * Non-blocking connect / TLS handshake / read / write with poll() deadlines
//     for connect & total transfer time.
//   * Header cap (64 KiB) and decompressed body cap (`max_body_bytes`).
//   * Framing per RFC 7230 §3.3.3: Transfer-Encoding: chunked > Content-Length > EOF.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "toy/net/tls_socket.hpp"
#include "toy/net/url.hpp"

namespace toy::net {

struct LoadOptions {
    std::filesystem::path file_sandbox_root = std::filesystem::current_path();
    // Extra PEM CA bundle trusted alongside system CAs (private PKI / tests only).
    // Empty = OS default verify paths only. Verification is always enforced.
    std::filesystem::path ca_file;
    uint32_t connect_timeout_ms = 3000;
    uint32_t total_timeout_ms = 8000;
    int max_redirects = 5;
    size_t max_body_bytes = 16u * 1024u * 1024u;
    size_t max_header_bytes = 64u * 1024u;
    // Optional HTTP User-Agent / Accept-Language overrides (CR/LF stripped on send).
    // Empty User-Agent keeps the engine default "ToyBrowser/0.10 (+cpp20)".
    std::string user_agent;
    std::string accept_language;
    bool allow_file = true;
    bool allow_http = true;
    bool allow_https = true;
};

struct FetchResult {
    bool ok = false;              // true for 2xx HTTP or successful file read
    bool transport_ok = false;    // true if a well-formed HTTP response was received (even 404)
    int status = 0;               // HTTP status code, or 200 for file://
    std::string status_text;
    Url requested_url;
    Url final_url;                // after redirects
    std::vector<std::pair<std::string, std::string>> headers;  // lowercased names, original order
    std::vector<uint8_t> body;
    std::vector<Url> redirect_chain;
    // One entry per attempted HTTPS connection in hop order (kept even when TLS
    // verification or a later redirect fails, for diagnostics & audit logs).
    std::vector<TlsHandshakeInfo> tls_handshakes;
    std::string error;

    std::optional<std::string_view> header(std::string_view lowercase_name) const;
    const TlsHandshakeInfo* last_tls() const {
        return tls_handshakes.empty() ? nullptr : &tls_handshakes.back();
    }
    std::string_view body_text() const {
        return std::string_view(reinterpret_cast<const char*>(body.data()), body.size());
    }
};

class ResourceLoader {
public:
    explicit ResourceLoader(LoadOptions opts = {});

    const LoadOptions& options() const { return opts_; }

    FetchResult fetch(const Url& url) const;
    FetchResult fetch(std::string_view url_str, const Url* base = nullptr) const;

    // Exposed for unit tests: decodes gzip (RFC 1952) or zlib-wrapped deflate bodies.
    static std::optional<std::vector<uint8_t>> decode_content_encoding(
        std::span<const uint8_t> encoded, std::string_view coding, size_t max_output);

private:
    FetchResult fetch_file(const Url& url) const;
    FetchResult fetch_http(const Url& start_url) const;
    FetchResult http_single(const Url& url, std::vector<TlsHandshakeInfo>& tls_log) const;

    LoadOptions opts_;
    std::filesystem::path canonical_root_;
};

// Decompresses an RFC 1952 gzip member and verifies CRC32 + ISIZE trailers.
std::optional<std::vector<uint8_t>> gunzip(std::span<const uint8_t> gz, size_t max_output);

}  // namespace toy::net
