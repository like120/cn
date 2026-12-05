#include "toy/net/url.hpp"

#include <algorithm>
#include <cctype>
#include <vector>

#include "toy/util/string.hpp"

namespace toy::net {

namespace {

bool is_unreserved(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
           c == '.' || c == '_' || c == '~';
}

bool is_sub_delim(char c) {
    switch (c) {
        case '!': case '$': case '&': case '\'': case '(':
        case ')': case '*': case '+': case ',': case ';': case '=':
            return true;
        default:
            return false;
    }
}

// RFC 3986 §6.2.2.1: decode percent-escapes of UNRESERVED characters, uppercase
// hex digits of remaining escapes, percent-encode disallowed raw bytes.
std::string normalize_component(std::string_view raw, std::string_view allowed_extra) {
    std::string out;
    out.reserve(raw.size());
    static constexpr char kHex[] = "0123456789ABCDEF";
    for (size_t i = 0; i < raw.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c == '%' && i + 2 < raw.size()) {
            const int h1 = util::hex_value(raw[i + 1]);
            const int h2 = util::hex_value(raw[i + 2]);
            if (h1 >= 0 && h2 >= 0) {
                const char decoded = static_cast<char>((h1 << 4) | h2);
                if (is_unreserved(decoded)) {
                    out.push_back(decoded);
                } else {
                    out.push_back('%');
                    out.push_back(kHex[h1]);
                    out.push_back(kHex[h2]);
                }
                i += 2;
                continue;
            }
        }
        if (is_unreserved(static_cast<char>(c)) || is_sub_delim(static_cast<char>(c)) ||
            allowed_extra.find(static_cast<char>(c)) != std::string_view::npos) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

bool is_dot(std::string_view seg) { return seg == "." || util::ascii_iequals(seg, "%2e"); }
bool is_dotdot(std::string_view seg) {
    return seg == ".." || util::ascii_iequals(seg, ".%2e") || util::ascii_iequals(seg, "%2e.") ||
           util::ascii_iequals(seg, "%2e%2e");
}

std::string_view trim_c0_ws(std::string_view s) {
    size_t b = 0, e = s.size();
    while (b < e && static_cast<unsigned char>(s[b]) <= 0x20) ++b;
    while (e > b && static_cast<unsigned char>(s[e - 1]) <= 0x20) --e;
    return s.substr(b, e - b);
}

bool parse_authority(std::string_view auth, Url& u) {
    // Strip userinfo (not sent to file/http transports; credentials in URLs rejected).
    const size_t at = auth.rfind('@');
    if (at != std::string_view::npos) return false;  // user:pass@host unsupported by design
    if (u.scheme == "file") {
        if (auth.empty() || util::ascii_iequals(auth, "localhost")) {
            u.host.clear();
            u.port = 0;
            return true;
        }
        return false;  // remote file://host/ shares rejected (security boundary)
    }
    if (auth.empty()) return false;

    std::string_view host_part = auth;
    std::string_view port_part;
    if (auth.front() == '[') {
        const size_t close = auth.find(']');
        if (close == std::string_view::npos) return false;
        host_part = auth.substr(0, close + 1);
        const std::string_view inner = host_part.substr(1, host_part.size() - 2);
        if (inner.find(':') == std::string_view::npos) return false;
        for (char c : inner) {
            const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                            (c >= 'A' && c <= 'F') || c == ':' || c == '.';
            if (!ok) return false;
        }
        if (close + 1 < auth.size()) {
            if (auth[close + 1] != ':') return false;
            port_part = auth.substr(close + 2);
        }
    } else {
        const size_t colon = auth.rfind(':');
        if (colon != std::string_view::npos) {
            host_part = auth.substr(0, colon);
            port_part = auth.substr(colon + 1);
        }
        if (host_part.empty()) return false;
        for (char c : host_part) {
            if (static_cast<unsigned char>(c) <= 0x20 || c == '/' || c == '?' || c == '#' ||
                c == '\\') {
                return false;
            }
        }
    }
    u.host = util::to_ascii_lower(std::string(host_part));
    u.port = 0;
    if (!port_part.empty()) {
        uint32_t p = 0;
        for (char c : port_part) {
            if (c < '0' || c > '9') return false;
            p = p * 10u + static_cast<uint32_t>(c - '0');
            if (p > 65535u) return false;
        }
        u.port = static_cast<uint16_t>(p);
        const uint16_t default_port = (u.scheme == "http") ? 80 : (u.scheme == "https") ? 443 : 0;
        if (u.port == default_port) u.port = 0;  // normalize explicit default port
    }
    return true;
}

}  // namespace

uint16_t Url::effective_port() const {
    if (port != 0) return port;
    if (scheme == "http") return 80;
    if (scheme == "https") return 443;
    return 0;
}

std::string Url::host_header() const {
    if (port != 0) return host + ":" + std::to_string(port);
    return host;
}

std::string Url::request_target() const {
    std::string t = path.empty() ? "/" : path;
    if (has_query) t += "?" + query;
    return t;
}

std::string Url::without_fragment() const { return serialize(false); }

std::string Url::serialize(bool include_fragment) const {
    std::string out = scheme + ":";
    if (is_http() || scheme == "file") {
        out += "//";
        if (port != 0) {
            out += host + ":" + std::to_string(port);
        } else {
            out += host;
        }
    }
    out += path.empty() && is_http() ? "/" : path;
    if (has_query) out += "?" + query;
    if (include_fragment && has_fragment) out += "#" + fragment;
    return out;
}

std::string percent_decode(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            const int h1 = util::hex_value(s[i + 1]);
            const int h2 = util::hex_value(s[i + 2]);
            if (h1 >= 0 && h2 >= 0) {
                out.push_back(static_cast<char>((h1 << 4) | h2));
                i += 2;
                continue;
            }
        }
        out.push_back(s[i]);
    }
    return out;
}

std::string percent_encode(std::string_view s, std::string_view extra_allowed) {
    return normalize_component(s, extra_allowed);
}

std::string remove_dot_segments(std::string_view path) {
    // Segment-stack implementation equivalent to RFC 3986 §5.2.4, preserving
    // leading '/' and trailing '/' (or trailing '.' / '..' directory semantics).
    const bool leading_slash = !path.empty() && path.front() == '/';
    bool trailing_slash = !path.empty() && path.back() == '/';
    std::vector<std::string_view> segs;
    size_t i = 0;
    while (i <= path.size()) {
        const size_t slash = path.find('/', i);
        const size_t end = (slash == std::string_view::npos) ? path.size() : slash;
        if (end > i) segs.push_back(path.substr(i, end - i));
        if (slash == std::string_view::npos) break;
        i = slash + 1;
    }
    if (!segs.empty() && (is_dot(segs.back()) || is_dotdot(segs.back()))) trailing_slash = true;

    std::vector<std::string_view> out;
    for (std::string_view seg : segs) {
        if (is_dot(seg)) continue;
        if (is_dotdot(seg)) {
            if (!out.empty()) out.pop_back();
            continue;
        }
        out.push_back(seg);
    }
    std::string res;
    if (leading_slash) res.push_back('/');
    for (size_t k = 0; k < out.size(); ++k) {
        if (k > 0) res.push_back('/');
        res += out[k];
    }
    if (trailing_slash && (res.empty() || res.back() != '/')) res.push_back('/');
    return res;
}

std::optional<Url> parse_url(std::string_view raw_input, const Url* base) {
    std::string_view raw = trim_c0_ws(raw_input);
    // WHATWG: tab & newline anywhere in the URL are removed.
    std::string cleaned;
    cleaned.reserve(raw.size());
    for (char c : raw) {
        if (c != '\t' && c != '\r' && c != '\n') cleaned.push_back(c);
    }
    raw = cleaned;

    // Backslashes in special schemes (http/https/file) are treated as '/' per WHATWG.
    Url u;
    size_t pos = 0;
    bool has_scheme = false;
    const size_t colon = raw.find(':');
    if (colon != std::string_view::npos && colon > 0) {
        const char c0 = raw[0];
        bool scheme_chars = (c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z');
        for (size_t i = 1; scheme_chars && i < colon; ++i) {
            const char c = raw[i];
            scheme_chars = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                           (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.';
        }
        if (scheme_chars) {
            u.scheme = util::to_ascii_lower(std::string(raw.substr(0, colon)));
            if (u.scheme != "http" && u.scheme != "https" && u.scheme != "file") {
                return std::nullopt;  // unsupported scheme (javascript:, data:, ftp:, ...)
            }
            pos = colon + 1;
            has_scheme = true;
        }
    }

    auto replace_backslashes = [](std::string_view s) {
        std::string t(s);
        std::replace(t.begin(), t.end(), '\\', '/');
        return t;
    };

    if (!has_scheme) {
        if (!base || !base->valid()) return std::nullopt;
        u.scheme = base->scheme;
        u.host = base->host;
        u.port = base->port;
    }

    const std::string rest = replace_backslashes(raw.substr(pos));
    // Split off fragment then query from `rest` (WHATWG / RFC 3986 §5.2 step 3).
    const size_t hash = rest.find('#');
    const std::string_view before_frag =
        hash == std::string::npos ? std::string_view(rest) : std::string_view(rest).substr(0, hash);
    if (hash != std::string::npos) {
        u.has_fragment = true;
        u.fragment = normalize_component(std::string_view(rest).substr(hash + 1), "?:/@!$&'()*+,;=");
    }
    const size_t qmark = before_frag.find('?');
    const std::string_view before_query = qmark == std::string_view::npos
                                              ? before_frag
                                              : before_frag.substr(0, qmark);
    if (qmark != std::string_view::npos) {
        u.has_query = true;
        u.query = normalize_component(before_frag.substr(qmark + 1), "/?:@!$&'()*+,;=");
    }

    if (before_query.rfind("//", 0) == 0) {
        const size_t slash = before_query.find('/', 2);
        const std::string_view auth = slash == std::string_view::npos
                                          ? before_query.substr(2)
                                          : before_query.substr(2, slash - 2);
        if (!parse_authority(auth, u)) return std::nullopt;
        const std::string_view p = slash == std::string_view::npos ? std::string_view{} : before_query.substr(slash);
        const std::string norm = remove_dot_segments(normalize_component(p, "/:@"));
        u.path = norm.empty() && (u.is_http() || !u.host.empty()) ? "/" : norm;
    } else if (has_scheme) {
        if (u.scheme == "file") {
            u.host.clear();
            const std::string norm = normalize_component(before_query, "/:@");
            u.path = remove_dot_segments(!norm.empty() && norm.front() == '/' ? norm : "/" + norm);
        } else {
            // http:foo without // is treated as relative to base if same scheme (WHATWG),
            // otherwise invalid authority-less HTTP URL.
            if (base && base->valid() && base->scheme == u.scheme) {
                u.host = base->host;
                u.port = base->port;
                if (!before_query.empty() && before_query.front() == '/') {
                    u.path = remove_dot_segments(normalize_component(before_query, "/:@"));
                } else {
                    const size_t last = base->path.rfind('/');
                    const std::string merged = (last == std::string::npos ? std::string("/") : base->path.substr(0, last + 1)) +
                                               std::string(before_query);
                    u.path = remove_dot_segments(normalize_component(merged, "/:@"));
                }
                if (!before_query.empty() && qmark == std::string_view::npos) u.has_query = false;
            } else {
                return std::nullopt;
            }
        }
    } else {
        // Relative reference against base (RFC 3986 §5.2.2).
        if (!before_query.empty() && before_query.front() == '/') {
            u.path = remove_dot_segments(normalize_component(before_query, "/:@"));
        } else if (before_query.empty()) {
            u.path = base->path;
            if (qmark == std::string_view::npos) {
                u.has_query = base->has_query;
                u.query = base->query;
            }
        } else {
            const size_t last = base->path.rfind('/');
            const std::string prefix = (!base->host.empty() || base->scheme == "file")
                                           ? (last == std::string::npos ? "/" : base->path.substr(0, last + 1))
                                           : (last == std::string::npos ? "" : base->path.substr(0, last + 1));
            u.path = remove_dot_segments(prefix + normalize_component(before_query, "/:@"));
        }
        if (u.path.empty() && u.is_http()) u.path = "/";
    }

    if (u.is_http() && u.host.empty()) return std::nullopt;
    if (u.scheme == "file" && (u.path.empty() || u.path.front() != '/')) return std::nullopt;
    u.is_valid = true;
    return u;
}

std::optional<Url> resolve_url(const Url& base, std::string_view reference) {
    return parse_url(reference, &base);
}

}  // namespace toy::net
