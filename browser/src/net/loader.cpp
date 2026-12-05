#include "toy/net/loader.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstring>
#include <fstream>
#include <memory>
#include <set>

#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include "socket_util.hpp"
#include "toy/paint/png.hpp"
#include "toy/util/string.hpp"

namespace toy::net {

namespace {

using Clock = detail::NetClock;
using detail::remaining_ms;

struct UniqueFd {
    int fd = -1;
    UniqueFd() = default;
    explicit UniqueFd(int f) : fd(f) {}
    ~UniqueFd() {
        if (fd >= 0) ::close(fd);
    }
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;
    UniqueFd(UniqueFd&& o) noexcept : fd(o.fd) { o.fd = -1; }
    UniqueFd& operator=(UniqueFd&& o) noexcept {
        if (this != &o) {
            if (fd >= 0) ::close(fd);
            fd = o.fd;
            o.fd = -1;
        }
        return *this;
    }
    explicit operator bool() const { return fd >= 0; }
};

uint32_t read_le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

bool path_is_within(const std::filesystem::path& root, const std::filesystem::path& candidate) {
    auto [r_it, c_it] = std::mismatch(root.begin(), root.end(), candidate.begin(), candidate.end());
    return r_it == root.end();
}

bool has_token_ci(std::string_view header_val, std::string_view token) {
    size_t i = 0;
    while (i < header_val.size()) {
        const size_t comma = header_val.find(',', i);
        const size_t end = comma == std::string_view::npos ? header_val.size() : comma;
        auto part = util::trim_ascii_whitespace(header_val.substr(i, end - i));
        // Strip parameters like "; q=..." or extensions.
        const size_t semi = part.find(';');
        if (semi != std::string_view::npos) part = util::trim_ascii_whitespace(part.substr(0, semi));
        if (util::ascii_iequals(part, token)) return true;
        if (comma == std::string_view::npos) break;
        i = comma + 1;
    }
    return false;
}

FetchResult make_error(const Url& url, std::string err) {
    FetchResult r;
    r.requested_url = url;
    r.final_url = url;
    r.error = std::move(err);
    return r;
}

int connect_http_socket(const Url& url, const LoadOptions& opts, Clock::time_point total_deadline,
                        std::string& err) {
    const std::string host = (!url.host.empty() && url.host.front() == '[')
                                 ? url.host.substr(1, url.host.size() - 2)
                                 : url.host;
    // Browsers strip a single trailing root dot before getaddrinfo() so FQDNs like
    // "localhost." also match /etc/hosts entries on glibc (HTTP Host: stays as-is).
    const std::string dns_host =
        (host.size() > 1 && host.back() == '.') ? host.substr(0, host.size() - 1) : host;
    const std::string port = std::to_string(url.effective_port());
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo* res = nullptr;
    const int gai = ::getaddrinfo(dns_host.c_str(), port.c_str(), &hints, &res);
    if (gai != 0 || !res) {
        err = "DNS resolution failed for " + host + ": " + ::gai_strerror(gai);
        return -1;
    }
    struct AddrGuard {
        addrinfo* p;
        ~AddrGuard() { if (p) ::freeaddrinfo(p); }
    } guard{res};
    if (Clock::now() >= total_deadline) {
        err = "DNS resolution exceeded total timeout for " + host;
        return -1;
    }

    const auto connect_deadline = std::min(total_deadline, Clock::now() + std::chrono::milliseconds(opts.connect_timeout_ms));
    std::string last_err = "no usable address";
    for (addrinfo* ai = res; ai; ai = ai->ai_next) {
        if (remaining_ms(connect_deadline) == 0) {
            last_err = "connect timed out";
            break;
        }
        UniqueFd sock(::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol));
        if (!sock) {
            last_err = std::strerror(errno);
            continue;
        }
        const int flags = ::fcntl(sock.fd, F_GETFL, 0);
        if (flags < 0 || ::fcntl(sock.fd, F_SETFL, flags | O_NONBLOCK) < 0) {
            last_err = "fcntl(O_NONBLOCK) failed";
            continue;
        }
        const int rc = ::connect(sock.fd, ai->ai_addr, ai->ai_addrlen);
        if (rc == 0) return sock.fd == -1 ? -1 : [&] { int f = sock.fd; sock.fd = -1; return f; }();
        if (errno != EINPROGRESS && errno != EWOULDBLOCK && errno != EINTR) {
            last_err = std::strerror(errno);
            continue;
        }
        int pr = -1;
        do {
            pollfd pfd{sock.fd, POLLOUT, 0};
            const int timeout = remaining_ms(connect_deadline);
            pr = timeout == 0 ? 0 : ::poll(&pfd, 1, timeout);
        } while (pr < 0 && errno == EINTR);
        if (pr <= 0) {
            last_err = (pr == 0) ? "connect timed out" : std::strerror(errno);
            if (pr == 0) break;  // shared connect_deadline exhausted; no point dialing next addr
            continue;
        }
        int so_err = 0;
        socklen_t slen = sizeof(so_err);
        if (::getsockopt(sock.fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) < 0 || so_err != 0) {
            last_err = std::strerror(so_err != 0 ? so_err : errno);
            continue;
        }
        const int out_fd = sock.fd;
        sock.fd = -1;
        return out_fd;
    }
    err = "connect to " + host + ":" + port + " failed: " + last_err;
    return -1;
}

bool send_all_plain(int fd, std::string_view data, Clock::time_point deadline, std::string& err) {
    size_t sent = 0;
    while (sent < data.size()) {
        if (remaining_ms(deadline) == 0) {
            err = "send timed out";
            return false;
        }
        const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (!detail::poll_until(fd, POLLOUT, deadline, "send", err)) return false;
            continue;
        }
        err = std::string("send failed: ") + std::strerror(errno);
        return false;
    }
    return true;
}

// Pulls more bytes from socket into `buf` before `deadline`. Returns 1 on data,
// 0 on clean EOF, -1 on error/timeout.
int recv_more_plain(int fd, std::vector<uint8_t>& buf, Clock::time_point deadline, size_t hard_cap,
                    std::string& err) {
    if (buf.size() >= hard_cap) {
        err = "response exceeded size limit";
        return -1;
    }
    if (!detail::poll_until(fd, POLLIN, deadline, "read", err)) return -1;
    uint8_t tmp[16384];
    const ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
    if (n > 0) {
        buf.insert(buf.end(), tmp, tmp + n);
        return 1;
    }
    if (n == 0) return 0;
    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) return 1;
    err = std::string("recv failed: ") + std::strerror(errno);
    return -1;
}

// Uniform byte-stream transport so the HTTP/1.1 state machine is agnostic to TCP vs TLS.
class Transport {
public:
    virtual ~Transport() = default;
    virtual bool send_all(std::string_view data, Clock::time_point deadline, std::string& err) = 0;
    virtual int recv_more(std::vector<uint8_t>& buf, Clock::time_point deadline, size_t hard_cap,
                          std::string& err) = 0;
};

class PlainTransport final : public Transport {
public:
    explicit PlainTransport(int fd) : fd_(fd) {}
    bool send_all(std::string_view data, Clock::time_point deadline, std::string& err) override {
        return send_all_plain(fd_.fd, data, deadline, err);
    }
    int recv_more(std::vector<uint8_t>& buf, Clock::time_point deadline, size_t hard_cap,
                  std::string& err) override {
        return recv_more_plain(fd_.fd, buf, deadline, hard_cap, err);
    }

private:
    UniqueFd fd_;
};

class TlsTransport final : public Transport {
public:
    // Takes ownership of `fd` unconditionally. `tls_log` outlives this transport;
    // destructor appends the final handshake record (including any late unclean EOF).
    TlsTransport(int fd, std::string_view host, const LoadOptions& opts,
                 Clock::time_point deadline, std::vector<TlsHandshakeInfo>& tls_log)
        : tls_log_(tls_log) {
        TlsConfig cfg;
        cfg.extra_ca_file = opts.ca_file;
        ok_ = tls_.handshake(fd, host, cfg, deadline, err_);
    }
#if defined(__ANDROID__)
    TlsTransport(std::string_view host, uint16_t port, const LoadOptions& opts,
                 Clock::time_point deadline, std::vector<TlsHandshakeInfo>& tls_log)
        : tls_log_(tls_log) {
        TlsConfig cfg;
        cfg.extra_ca_file = opts.ca_file;
        ok_ = tls_.connect_and_handshake(host, port, opts.connect_timeout_ms, cfg, deadline, err_);
    }
#endif
    ~TlsTransport() override { tls_log_.push_back(tls_.info()); }

    bool ok() const { return ok_; }
    const std::string& error() const { return err_; }

    bool send_all(std::string_view data, Clock::time_point deadline, std::string& err) override {
        return tls_.send_all(data, deadline, err);
    }
    int recv_more(std::vector<uint8_t>& buf, Clock::time_point deadline, size_t hard_cap,
                  std::string& err) override {
        return tls_.recv_more(buf, deadline, hard_cap, err);
    }

private:
    TlsSocket tls_;
    std::vector<TlsHandshakeInfo>& tls_log_;
    bool ok_ = false;
    std::string err_;
};

size_t find_header_end(const std::vector<uint8_t>& buf, size_t start) {
    if (buf.size() < start + 4) return std::string::npos;
    static constexpr std::string_view kHeaderTerm = "\r\n\r\n";
    const auto it = std::search(buf.begin() + static_cast<std::ptrdiff_t>(start), buf.end(),
                                kHeaderTerm.begin(), kHeaderTerm.end());
    return it == buf.end() ? std::string::npos : static_cast<size_t>(it - buf.begin());
}

bool parse_header_block(std::string_view block, FetchResult& out, std::string& err) {
    const size_t first_end = block.find("\r\n");
    const std::string_view status_line =
        first_end == std::string_view::npos ? block : block.substr(0, first_end);
    if (status_line.size() < 12 || status_line.rfind("HTTP/", 0) != 0) {
        err = "malformed HTTP status line";
        return false;
    }
    const size_t sp = status_line.find(' ');
    if (sp == std::string_view::npos || sp + 4 > status_line.size()) {
        err = "malformed HTTP status code";
        return false;
    }
    int code = 0;
    for (size_t i = sp + 1; i < sp + 4; ++i) {
        if (status_line[i] < '0' || status_line[i] > '9') {
            err = "non-numeric HTTP status code";
            return false;
        }
        code = code * 10 + (status_line[i] - '0');
    }
    if (code < 100 || code > 599) {
        err = "out-of-range HTTP status code";
        return false;
    }
    out.status = code;
    if (sp + 4 < status_line.size()) {
        size_t rs = sp + 4;
        if (status_line[rs] == ' ') ++rs;
        out.status_text = std::string(status_line.substr(rs));
    }
    size_t pos = first_end == std::string_view::npos ? block.size() : first_end + 2;
    while (pos < block.size()) {
        const size_t eol = block.find("\r\n", pos);
        const size_t end = eol == std::string_view::npos ? block.size() : eol;
        const std::string_view line = block.substr(pos, end - pos);
        if (!line.empty()) {
            const size_t colon = line.find(':');
            if (colon == std::string_view::npos || colon == 0) {
                err = "malformed HTTP header line";
                return false;
            }
            std::string name = util::to_ascii_lower(std::string(util::trim_ascii_whitespace(line.substr(0, colon))));
            std::string val(util::trim_ascii_whitespace(line.substr(colon + 1)));
            out.headers.emplace_back(std::move(name), std::move(val));
        }
        if (eol == std::string_view::npos) break;
        pos = eol + 2;
    }
    return true;
}

}  // namespace

std::optional<std::string_view> FetchResult::header(std::string_view lowercase_name) const {
    // Per RFC 7230 §3.2.2: combine repeated headers in order (last-write lookup helper
    // returns the last value, which is what single-valued headers require).
    for (auto it = headers.rbegin(); it != headers.rend(); ++it) {
        if (it->first == lowercase_name) return std::string_view(it->second);
    }
    return std::nullopt;
}

std::optional<std::vector<uint8_t>> gunzip(std::span<const uint8_t> gz, size_t max_output) {
    if (gz.size() < 18 || gz[0] != 0x1F || gz[1] != 0x8B || gz[2] != 8) return std::nullopt;
    const uint8_t flg = gz[3];
    if (flg & 0xE0u) return std::nullopt;  // reserved bits must be zero (RFC 1952 §2.3.1)
    size_t pos = 10;
    if (flg & 0x04u) {  // FEXTRA
        if (pos + 2 > gz.size()) return std::nullopt;
        const size_t xlen = static_cast<size_t>(gz[pos]) | (static_cast<size_t>(gz[pos + 1]) << 8);
        pos += 2 + xlen;
    }
    auto skip_zstr = [&]() -> bool {
        while (pos < gz.size() && gz[pos] != 0) ++pos;
        if (pos >= gz.size()) return false;
        ++pos;
        return true;
    };
    if ((flg & 0x08u) && !skip_zstr()) return std::nullopt;  // FNAME
    if ((flg & 0x10u) && !skip_zstr()) return std::nullopt;  // FCOMMENT
    if (flg & 0x02u) {                                       // FHCRC
        if (pos + 2 > gz.size()) return std::nullopt;
        const uint16_t want = static_cast<uint16_t>(gz[pos] | (gz[pos + 1] << 8));
        const uint16_t got = static_cast<uint16_t>(paint::crc32(gz.subspan(0, pos)) & 0xFFFFu);
        if (want != got) return std::nullopt;
        pos += 2;
    }
    if (pos + 8 > gz.size()) return std::nullopt;
    const size_t trailer = gz.size() - 8;
    if (pos > trailer) return std::nullopt;
    const uint32_t want_crc = read_le32(gz.data() + trailer);
    const uint32_t want_size = read_le32(gz.data() + trailer + 4);
    auto out = paint::inflate_deflate_raw(gz.subspan(pos, trailer - pos), want_size, max_output);
    if (!out) return std::nullopt;
    if (paint::crc32(*out) != want_crc) return std::nullopt;
    if (static_cast<uint32_t>(out->size() & 0xFFFFFFFFu) != want_size) return std::nullopt;
    return out;
}

std::optional<std::vector<uint8_t>> ResourceLoader::decode_content_encoding(
    std::span<const uint8_t> encoded, std::string_view coding, size_t max_output) {
    const auto c = util::to_ascii_lower(std::string(util::trim_ascii_whitespace(coding)));
    if (c.empty() || c == "identity") {
        if (encoded.size() > max_output) return std::nullopt;
        return std::vector<uint8_t>(encoded.begin(), encoded.end());
    }
    if (c == "gzip" || c == "x-gzip") return gunzip(encoded, max_output);
    if (c == "deflate") {
        // HTTP historically used both zlib-wrapped (RFC 1950, correct) and raw deflate.
        if (auto z = paint::zlib_decompress(encoded, 0, max_output)) return z;
        return paint::inflate_deflate_raw(encoded, 0, max_output);
    }
    return std::nullopt;  // unsupported coding (e.g. br)
}

ResourceLoader::ResourceLoader(LoadOptions opts) : opts_(std::move(opts)) {
    std::error_code ec;
    auto root = opts_.file_sandbox_root;
    if (root.empty()) root = std::filesystem::current_path();
    canonical_root_ = std::filesystem::weakly_canonical(std::filesystem::absolute(root, ec), ec);
    if (ec) canonical_root_.clear();
}

FetchResult ResourceLoader::fetch(std::string_view url_str, const Url* base) const {
    auto u = parse_url(url_str, base);
    if (!u) return make_error({}, "invalid or unsupported URL: " + std::string(url_str));
    return fetch(*u);
}

FetchResult ResourceLoader::fetch(const Url& url) const {
    if (!url.valid()) return make_error(url, "invalid URL");
    if (url.scheme == "file") {
        if (!opts_.allow_file) return make_error(url, "file:// access disabled");
        return fetch_file(url);
    }
    if (url.scheme == "https") {
        if (!opts_.allow_https) return make_error(url, "https:// access disabled");
        return fetch_http(url);
    }
    if (url.scheme == "http") {
        if (!opts_.allow_http) return make_error(url, "http:// access disabled");
        return fetch_http(url);
    }
    return make_error(url, "unsupported URL scheme: " + url.scheme);
}

FetchResult ResourceLoader::fetch_file(const Url& url) const {
    namespace fs = std::filesystem;
    if (!url.host.empty()) return make_error(url, "remote file:// hosts are blocked");
    if (canonical_root_.empty()) return make_error(url, "invalid file sandbox root");

    const std::string decoded = percent_decode(url.path);
    if (decoded.find('\0') != std::string::npos) return make_error(url, "NUL byte in file path");

    std::error_code ec;
    // file:///abs/path names a host-absolute path; the sandbox permits it iff its
    // canonical form stays inside canonical_root_ (no `..` or symlink escape).
    fs::path candidate = fs::weakly_canonical(fs::path(decoded), ec);
    if (ec || !path_is_within(canonical_root_, candidate)) {
        return make_error(url, "path escapes file sandbox root");
    }
    Url effective = url;
    if (fs::is_directory(candidate, ec) && !ec) {
        candidate = fs::weakly_canonical(candidate / "index.html", ec);
        if (ec || !path_is_within(canonical_root_, candidate)) {
            return make_error(url, "index.html escapes file sandbox root");
        }
        effective.path = url.path;
        if (effective.path.empty() || effective.path.back() != '/') effective.path.push_back('/');
        effective.path += "index.html";
    }
    if (!fs::is_regular_file(candidate, ec) || ec) {
        FetchResult r = make_error(url, "file not found: " + candidate.string());
        r.status = 404;
        return r;
    }
    const auto size = fs::file_size(candidate, ec);
    if (ec || size > opts_.max_body_bytes) {
        return make_error(url, "file too large or unreadable");
    }
    std::ifstream ifs(candidate, std::ios::binary);
    if (!ifs) return make_error(url, "cannot open file");
    FetchResult r;
    r.status = 200;
    r.status_text = "OK";
    r.requested_url = url;
    r.final_url = effective;
    r.body.resize(static_cast<size_t>(size));
    if (size > 0) {
        ifs.read(reinterpret_cast<char*>(r.body.data()), static_cast<std::streamsize>(size));
        if (!ifs) return make_error(url, "short read on file");
    }
    r.headers.emplace_back("content-length", std::to_string(r.body.size()));
    r.ok = true;
    r.transport_ok = true;
    return r;
}

FetchResult ResourceLoader::fetch_http(const Url& start_url) const {
    std::set<std::string> visited;
    Url cur = start_url;
    cur.has_fragment = false;
    cur.fragment.clear();
    std::vector<Url> chain;
    std::vector<TlsHandshakeInfo> tls_log;
    // Terminal-return helper: attaches every TLS handshake observed across all hops,
    // including when verification, redirect caps, or scheme policy fail later.
    auto finish = [&](FetchResult r) {
        r.tls_handshakes = std::move(tls_log);
        return r;
    };

    for (int step = 0;; ++step) {
        const std::string key = cur.without_fragment();
        if (!visited.insert(key).second) {
            return finish(make_error(start_url, "redirect loop detected at " + key));
        }
        if (cur.scheme != "http" && cur.scheme != "https") {
            return finish(make_error(start_url, "blocked redirect to non-HTTP(S) scheme: " + cur.scheme));
        }
        if (cur.scheme == "http" && !opts_.allow_http) {
            return finish(make_error(start_url, "blocked http:// hop (disabled by LoadOptions::allow_http)"));
        }
        if (cur.scheme == "https" && !opts_.allow_https) {
            return finish(make_error(start_url, "blocked https:// hop (disabled by LoadOptions::allow_https)"));
        }
        FetchResult res = http_single(cur, tls_log);
        res.requested_url = start_url;
        res.redirect_chain = chain;
        if (!res.transport_ok) return finish(std::move(res));

        const bool redirect_code = res.status == 301 || res.status == 302 || res.status == 303 ||
                                   res.status == 307 || res.status == 308;
        const auto loc = res.header("location");
        if (redirect_code && loc) {
            if (step >= opts_.max_redirects) {
                return finish(make_error(start_url, "too many redirects (> " + std::to_string(opts_.max_redirects) + ")"));
            }
            auto next = resolve_url(cur, *loc);
            if (!next) return finish(make_error(start_url, "invalid redirect Location: " + std::string(*loc)));
            if (next->scheme != "http" && next->scheme != "https") {
                return finish(make_error(start_url, "blocked redirect to disallowed scheme: " + next->scheme));
            }
            chain.push_back(*next);
            cur = *next;
            continue;
        }
        res.ok = res.status >= 200 && res.status < 300;
        if (!res.ok && res.error.empty()) {
            res.error = "HTTP " + std::to_string(res.status) + " " + res.status_text;
        }
        return finish(std::move(res));
    }
}

FetchResult ResourceLoader::http_single(const Url& url, std::vector<TlsHandshakeInfo>& tls_log) const {
    const auto total_deadline = Clock::now() + std::chrono::milliseconds(opts_.total_timeout_ms);
    std::string err;
    std::unique_ptr<Transport> transport;
#if defined(__ANDROID__)
    if (url.scheme == "https") {
        // Conscrypt SSLSocket owns both TCP connect and TLS on Android.
        auto tls = std::make_unique<TlsTransport>(url.host, url.effective_port(), opts_,
                                                  total_deadline, tls_log);
        if (!tls->ok()) return make_error(url, tls->error());
        transport = std::move(tls);
    } else {
        UniqueFd plain(connect_http_socket(url, opts_, total_deadline, err));
        if (!plain) return make_error(url, err);
        transport = std::make_unique<PlainTransport>(plain.fd);
        plain.fd = -1;
    }
#else
    UniqueFd sock(connect_http_socket(url, opts_, total_deadline, err));
    if (!sock) return make_error(url, err);
    if (url.scheme == "https") {
        auto tls = std::make_unique<TlsTransport>(sock.fd, url.host, opts_, total_deadline, tls_log);
        sock.fd = -1;  // ownership transferred unconditionally to TlsTransport
        if (!tls->ok()) return make_error(url, tls->error());
        transport = std::move(tls);
    } else {
        transport = std::make_unique<PlainTransport>(sock.fd);
        sock.fd = -1;
    }
#endif

    auto sanitize_field = [](std::string_view v) -> std::string {
        std::string out;
        out.reserve(v.size());
        for (char c : v) {
            if (c != '\r' && c != '\n' && c != '\0') out.push_back(c);
        }
        return std::string(util::trim_ascii_whitespace(out));
    };
    const std::string ua = opts_.user_agent.empty()
                               ? std::string("ToyBrowser/0.10 (+cpp20)")
                               : std::string(sanitize_field(opts_.user_agent));
    const std::string accept_lang = sanitize_field(opts_.accept_language);

    std::string req = "GET " + url.request_target() + " HTTP/1.1\r\n";
    req += "Host: " + url.host_header() + "\r\n";
    req += "User-Agent: " + (ua.empty() ? std::string("ToyBrowser/0.10 (+cpp20)") : ua) + "\r\n";
    req += "Accept: text/html,application/xhtml+xml,text/css;q=0.9,*/*;q=0.5\r\n";
    if (!accept_lang.empty()) req += "Accept-Language: " + accept_lang + "\r\n";
    req += "Accept-Encoding: gzip, deflate, identity\r\n";
    req += "Connection: close\r\n\r\n";
    if (!transport->send_all(req, total_deadline, err)) return make_error(url, err);

    std::vector<uint8_t> buf;
    buf.reserve(8192);
    bool eof = false;
    FetchResult res;
    res.requested_url = url;
    res.final_url = url;

    // 1. Read header block(s); skip informational 1xx responses (RFC 7230 §6.2).
    size_t body_start = 0;
    for (;;) {
        size_t hdr_end = std::string::npos;
        while ((hdr_end = find_header_end(buf, body_start)) == std::string::npos) {
            if (buf.size() - body_start > opts_.max_header_bytes) {
                return make_error(url, "HTTP headers exceed size limit");
            }
            const int rc = transport->recv_more(buf, total_deadline, opts_.max_header_bytes + body_start + 1, err);
            if (rc <= 0) return make_error(url, rc == 0 ? "EOF before HTTP headers" : err);
        }
        const std::string_view block(reinterpret_cast<const char*>(buf.data() + body_start),
                                     hdr_end - body_start);
        FetchResult parsed;
        parsed.requested_url = url;
        parsed.final_url = url;
        if (!parse_header_block(block, parsed, err)) return make_error(url, err);
        if (parsed.status >= 100 && parsed.status < 200 && parsed.status != 101) {
            body_start = hdr_end + 4;
            continue;
        }
        res.status = parsed.status;
        res.status_text = std::move(parsed.status_text);
        res.headers = std::move(parsed.headers);
        body_start = hdr_end + 4;
        break;
    }
    res.transport_ok = true;

    std::vector<uint8_t> body;
    const bool no_body_status = res.status == 204 || res.status == 304 || (res.status >= 100 && res.status < 200);
    if (no_body_status) {
        // No message body regardless of headers (RFC 7230 §3.3.3).
    } else if (res.header("transfer-encoding") &&
               has_token_ci(*res.header("transfer-encoding"), "chunked")) {
        // 2a. Incremental chunked transfer-coding decoder (RFC 7230 §4.1).
        enum class CState { kSize, kData, kDataCrLf, kTrailer, kDone };
        CState state = CState::kSize;
        size_t pos = body_start;
        size_t chunk_left = 0;
        while (state != CState::kDone) {
            if (state == CState::kSize) {
                size_t line_end = std::string::npos;
                while (true) {
                    for (size_t i = pos; i + 1 < buf.size(); ++i) {
                        if (buf[i] == '\r' && buf[i + 1] == '\n') {
                            line_end = i;
                            break;
                        }
                    }
                    if (line_end != std::string::npos) break;
                    if (buf.size() - pos > 8192) return make_error(url, "chunk-size line too long");
                    if (eof) return make_error(url, "EOF inside chunk-size");
                    const int rc = transport->recv_more(buf, total_deadline, (opts_.max_header_bytes + opts_.max_body_bytes + (opts_.max_body_bytes / 2) + (1u << 20)), err);
                    if (rc == 0) eof = true;
                    else if (rc < 0) return make_error(url, err);
                }
                const std::string_view line(reinterpret_cast<const char*>(buf.data() + pos), line_end - pos);
                size_t semi = line.find(';');
                auto hex = util::trim_ascii_whitespace(line.substr(0, semi == std::string_view::npos ? line.size() : semi));
                if (hex.empty() || hex.size() > 16) return make_error(url, "invalid chunk size");
                uint64_t sz = 0;
                for (char c : hex) {
                    const int hv = util::hex_value(c);
                    if (hv < 0) return make_error(url, "non-hex chunk size");
                    sz = (sz << 4) | static_cast<uint64_t>(hv);
                }
                if (sz > opts_.max_body_bytes || body.size() + sz > opts_.max_body_bytes) {
                    return make_error(url, "chunked body exceeds size limit");
                }
                pos = line_end + 2;
                chunk_left = static_cast<size_t>(sz);
                state = (sz == 0) ? CState::kTrailer : CState::kData;
            } else if (state == CState::kData) {
                while (pos == buf.size() && !eof) {
                    const int rc = transport->recv_more(buf, total_deadline, (opts_.max_header_bytes + opts_.max_body_bytes + (opts_.max_body_bytes / 2) + (1u << 20)), err);
                    if (rc == 0) eof = true;
                    else if (rc < 0) return make_error(url, err);
                }
                if (pos == buf.size() && eof) return make_error(url, "EOF inside chunk data");
                const size_t take = std::min(chunk_left, buf.size() - pos);
                body.insert(body.end(), buf.begin() + static_cast<std::ptrdiff_t>(pos),
                            buf.begin() + static_cast<std::ptrdiff_t>(pos + take));
                pos += take;
                chunk_left -= take;
                if (chunk_left == 0) state = CState::kDataCrLf;
            } else if (state == CState::kDataCrLf) {
                while (buf.size() - pos < 2 && !eof) {
                    const int rc = transport->recv_more(buf, total_deadline, (opts_.max_header_bytes + opts_.max_body_bytes + (opts_.max_body_bytes / 2) + (1u << 20)), err);
                    if (rc == 0) eof = true;
                    else if (rc < 0) return make_error(url, err);
                }
                if (buf.size() - pos < 2 || buf[pos] != '\r' || buf[pos + 1] != '\n') {
                    return make_error(url, "missing CRLF after chunk data");
                }
                pos += 2;
                state = CState::kSize;
            } else if (state == CState::kTrailer) {
                // Trailer section ends at the first empty line ("\r\n" on a line by itself).
                for (;;) {
                    size_t line_end = std::string::npos;
                    for (size_t i = pos; i + 1 < buf.size(); ++i) {
                        if (buf[i] == '\r' && buf[i + 1] == '\n') {
                            line_end = i;
                            break;
                        }
                    }
                    if (line_end != std::string::npos) {
                        if (line_end == pos) {
                            state = CState::kDone;
                            break;
                        }
                        pos = line_end + 2;
                        continue;
                    }
                    if (eof) return make_error(url, "EOF inside chunk trailers");
                    const int rc = transport->recv_more(buf, total_deadline, (opts_.max_header_bytes + opts_.max_body_bytes + (opts_.max_body_bytes / 2) + (1u << 20)), err);
                    if (rc == 0) eof = true;
                    else if (rc < 0) return make_error(url, err);
                }
            }
        }
    } else if (const auto cl = res.header("content-length")) {
        // 2b. Content-Length framing.
        const auto trimmed = util::trim_ascii_whitespace(*cl);
        if (trimmed.empty() || trimmed.size() > 19) return make_error(url, "invalid Content-Length");
        uint64_t want = 0;
        for (char c : trimmed) {
            if (c < '0' || c > '9') return make_error(url, "non-numeric Content-Length");
            want = want * 10 + static_cast<uint64_t>(c - '0');
        }
        if (want > opts_.max_body_bytes) return make_error(url, "Content-Length exceeds size limit");
        const size_t n = static_cast<size_t>(want);
        while (buf.size() - body_start < n && !eof) {
            const int rc = transport->recv_more(buf, total_deadline, body_start + n + 1, err);
            if (rc == 0) eof = true;
            else if (rc < 0) return make_error(url, err);
        }
        if (buf.size() - body_start < n) return make_error(url, "truncated body (Content-Length mismatch)");
        body.insert(body.end(), buf.begin() + static_cast<std::ptrdiff_t>(body_start),
                    buf.begin() + static_cast<std::ptrdiff_t>(body_start + n));
    } else {
        // 2c. Connection-close framing (read until EOF).
        body.insert(body.end(), buf.begin() + static_cast<std::ptrdiff_t>(body_start), buf.end());
        while (!eof) {
            buf.clear();
            const int rc = transport->recv_more(buf, total_deadline, opts_.max_body_bytes + 1, err);
            if (rc == 0) {
                eof = true;
                break;
            }
            if (rc < 0) return make_error(url, err);
            if (body.size() + buf.size() > opts_.max_body_bytes) {
                return make_error(url, "close-delimited body exceeds size limit");
            }
            body.insert(body.end(), buf.begin(), buf.end());
        }
    }

    if (const auto ce = res.header("content-encoding")) {
        auto decoded = decode_content_encoding(body, *ce, opts_.max_body_bytes);
        if (!decoded) return make_error(url, "failed to decode Content-Encoding: " + std::string(*ce));
        res.body = std::move(*decoded);
    } else {
        res.body = std::move(body);
    }
    return res;
}

}  // namespace toy::net
