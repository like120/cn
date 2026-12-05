// Phase 7 — URL parser & reference resolver (RFC 3986 / WHATWG URL subset).
//
// Supports hierarchical URLs used by the engine: http://, https:// (TLS 1.2+ via
// system OpenSSL), and sandboxed file://.
// Implements RFC 3986 §5.2 reference resolution & §5.2.4 dot-segment removal,
// percent-encoding/decoding, default ports, and IPv6 literal hosts ([::1]).
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace toy::net {

struct Url {
    std::string scheme;    // lowercase: "http" | "https" | "file"
    std::string host;      // lowercase hostname or "[::1]" (empty for local file://)
    uint16_t port = 0;     // explicit port, or 0 when default for scheme
    std::string path;      // percent-encoded canonical path starting with '/' (for authority URLs)
    std::string query;     // percent-encoded query without '?'
    std::string fragment;  // percent-encoded fragment without '#'
    bool has_query = false;
    bool has_fragment = false;
    bool is_valid = false;

    bool valid() const { return is_valid; }
    bool operator==(const Url&) const = default;

    uint16_t effective_port() const;
    std::string host_header() const;  // host[:port] (omits default port)
    // path[?query] for HTTP request-line; never empty ("/" minimum).
    std::string request_target() const;
    // URL without #fragment (cache / request identity).
    std::string without_fragment() const;
    std::string serialize(bool include_fragment = true) const;
    bool is_http() const { return scheme == "http" || scheme == "https"; }
};

// Parses `raw` (leading/trailing C0 controls & ASCII whitespace stripped per WHATWG).
// When `base` is non-null, resolves relative references per RFC 3986 §5.2.
std::optional<Url> parse_url(std::string_view raw, const Url* base = nullptr);
std::optional<Url> resolve_url(const Url& base, std::string_view reference);

// RFC 3986 §5.2.4 dot-segment removal on an already percent-encoded path.
std::string remove_dot_segments(std::string_view path);

// Percent helpers: invalid %XX sequences are preserved literally on decode input paths.
std::string percent_decode(std::string_view s);
std::string percent_encode(std::string_view s, std::string_view extra_allowed = "");

}  // namespace toy::net
