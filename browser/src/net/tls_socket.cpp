#include "toy/net/tls_socket.hpp"

#include <arpa/inet.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstring>
#include <mutex>
#include <sstream>

#include "../net/openssl_abi.hpp"
#include "../net/socket_util.hpp"

namespace toy::net {

namespace {

using Clock = detail::NetClock;

void ensure_openssl_initialized() {
    static std::once_flag once;
    std::call_once(once, [] {
        OPENSSL_init_ssl(OPENSSL_INIT_LOAD_SSL_STRINGS | OPENSSL_INIT_LOAD_CRYPTO_STRINGS, nullptr);
    });
}

std::string unbracket_host(std::string_view host) {
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
        return std::string(host.substr(1, host.size() - 2));
    }
    return std::string(host);
}

bool is_ip_literal(const std::string& host) {
    in_addr v4{};
    in6_addr v6{};
    return ::inet_pton(AF_INET, host.c_str(), &v4) == 1 ||
           ::inet_pton(AF_INET6, host.c_str(), &v6) == 1;
}

std::string format_openssl_errors(int max_entries = 3) {
    std::string out;
    for (int i = 0; i < max_entries; ++i) {
        const unsigned long code = ERR_get_error();
        if (code == 0) break;
        char buf[256]{};
        ERR_error_string_n(code, buf, sizeof(buf));
        if (!out.empty()) out += "; ";
        out += buf;
    }
    // Drain any remaining entries so later SSL_get_error() calls on this thread
    // never observe stale queue contents.
    ERR_clear_error();
    return out;
}

bool queue_has_unexpected_eof() {
    bool found = false;
    for (int i = 0; i < 16; ++i) {
        const unsigned long code = ERR_peek_error();
        if (code == 0) break;
        if (ERR_GET_REASON(code) == SSL_R_UNEXPECTED_EOF_WHILE_READING) found = true;
        (void)ERR_get_error();
    }
    ERR_clear_error();
    return found;
}

std::string name_cn(const X509_NAME* name) {
    if (!name) return {};
    char buf[256]{};
    const int n = X509_NAME_get_text_by_NID(name, NID_commonName, buf, sizeof(buf));
    if (n <= 0) return {};
    return std::string(buf, static_cast<size_t>(std::min<int>(n, sizeof(buf) - 1)));
}

std::string name_oneline(const X509_NAME* name) {
    if (!name) return {};
    char buf[512]{};
    if (!X509_NAME_oneline(name, buf, sizeof(buf))) return {};
    buf[sizeof(buf) - 1] = '\0';
    return std::string(buf);
}

void capture_certificate(const X509* cert, TlsHandshakeInfo& info) {
    if (!cert) return;
    info.peer_subject_cn = name_cn(X509_get_subject_name(cert));
    info.peer_issuer_cn = name_cn(X509_get_issuer_name(cert));
    info.peer_subject = name_oneline(X509_get_subject_name(cert));

    auto* names = static_cast<detail::GeneralNames*>(
        X509_get_ext_d2i(cert, NID_subject_alt_name, nullptr, nullptr));
    if (!names) {
        ERR_clear_error();  // absence of subjectAltName is normal for legacy CN-only certs
        return;
    }
    // Bound work on hostile certificates with thousands of SAN entries.
    constexpr int kMaxSanEntries = 64;
    constexpr size_t kMaxNameLen = 253;
    const int count = std::min(detail::general_names_count(names), kMaxSanEntries * 4);
    for (int i = 0; i < count; ++i) {
        if (info.peer_dns_names.size() + info.peer_ip_addresses.size() >=
            static_cast<size_t>(kMaxSanEntries)) {
            break;
        }
        const GENERAL_NAME* gn = detail::general_names_at(names, i);
        if (!gn) continue;
        if (gn->type == GEN_DNS && gn->d.dNSName) {
            const auto* data = ASN1_STRING_get0_data(gn->d.dNSName);
            const int len = ASN1_STRING_length(gn->d.dNSName);
            if (!data || len <= 0) continue;
            const std::string_view sv(reinterpret_cast<const char*>(data), static_cast<size_t>(len));
            if (sv.find('\0') != std::string_view::npos) continue;  // never log truncated NUL names
            info.peer_dns_names.emplace_back(sv.substr(0, kMaxNameLen));
        } else if (gn->type == GEN_IPADD && gn->d.iPAddress) {
            const auto* data = ASN1_STRING_get0_data(gn->d.iPAddress);
            const int len = ASN1_STRING_length(gn->d.iPAddress);
            char text[INET6_ADDRSTRLEN]{};
            const char* ok = nullptr;
            if (data && len == 4) ok = ::inet_ntop(AF_INET, data, text, sizeof(text));
            else if (data && len == 16) ok = ::inet_ntop(AF_INET6, data, text, sizeof(text));
            if (ok) info.peer_ip_addresses.emplace_back(text);
        }
    }
    detail::general_names_free(names);
}

void join_names(std::ostream& os, const std::vector<std::string>& names, size_t max_show = 6) {
    const size_t show = std::min(names.size(), max_show);
    for (size_t i = 0; i < show; ++i) {
        if (i) os << ",";
        os << names[i];
    }
    if (names.size() > show) os << ",...(+" << (names.size() - show) << ")";
}

}  // namespace

std::string TlsHandshakeInfo::summary() const {
    std::ostringstream os;
    os << (protocol_version.empty() ? "TLS(unnegotiated)" : protocol_version);
    os << " cipher=" << (cipher_suite.empty() ? "-" : cipher_suite);
    os << " host=" << (host.empty() ? "-" : host);
    os << " sni=" << (sni_host.empty() ? "none" : sni_host);
    os << " verified=" << (verified ? "yes" : "no");
    if (!peer_subject_cn.empty()) os << " CN=" << peer_subject_cn;
    if (!peer_issuer_cn.empty()) os << " issuer=" << peer_issuer_cn;
    if (!peer_dns_names.empty() || !peer_ip_addresses.empty()) {
        os << " SAN=[";
        join_names(os, peer_dns_names);
        if (!peer_dns_names.empty() && !peer_ip_addresses.empty()) os << ",";
        join_names(os, peer_ip_addresses);
        os << "]";
    }
    if (verify_result != X509_V_OK) {
        os << " verify_err=\"" << X509_verify_cert_error_string(verify_result) << "\" ("
           << verify_result << ")";
    }
    os << " " << handshake_ms << "ms";
    if (unclean_eof) os << " unclean-eof";
    if (!error.empty()) os << " error=\"" << error << "\"";
    return os.str();
}

struct TlsSocket::Impl {
    int fd = -1;
    SSL_CTX* ctx = nullptr;
    SSL* ssl = nullptr;
    bool handshake_done = false;
    bool fatal_error = false;
    bool peer_captured = false;
    bool eof = false;
    TlsHandshakeInfo info;

    ~Impl() { close(); }

    void close() noexcept {
        if (ssl) {
            if (handshake_done && !fatal_error) {
                // Best-effort close_notify on a non-blocking fd; never wait in teardown.
                ERR_clear_error();
                (void)SSL_shutdown(ssl);
                ERR_clear_error();
            }
            SSL_free(ssl);
            ssl = nullptr;
        }
        if (ctx) {
            SSL_CTX_free(ctx);
            ctx = nullptr;
        }
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
        handshake_done = false;
        fatal_error = false;
        eof = false;
    }

    // Runs OpenSSL's standard chain + hostname/IP verification unchanged. In TLS 1.3,
    // when verification fails, SSL_get1_peer_certificate() returns null because no
    // session is established; capturing the leaf from X509_STORE_CTX here lets error
    // logs report the rejected cert's CN / SANs without ever weakening verification.
    static int cert_verify_cb(X509_STORE_CTX* store_ctx, void* arg) {
        if (!store_ctx) return 0;
        auto* self = static_cast<Impl*>(arg);
        const int rc = X509_verify_cert(store_ctx);
        if (self) {
            if (!self->peer_captured) {
                if (const X509* cert = X509_STORE_CTX_get0_cert(store_ctx)) {
                    capture_certificate(cert, self->info);  // borrowed pointer; read-only
                    self->peer_captured = true;
                }
            }
            if (rc <= 0) self->info.verify_result = X509_STORE_CTX_get_error(store_ctx);
        }
        return rc > 0 ? 1 : 0;
    }

    void capture_peer() {
        if (!ssl) return;
        if (const char* v = SSL_get_version(ssl); v && *v) info.protocol_version = v;
        if (const SSL_CIPHER* c = SSL_get_current_cipher(ssl)) {
            if (const char* n = SSL_CIPHER_get_name(c); n && *n) info.cipher_suite = n;
        }
        info.verify_result = SSL_get_verify_result(ssl);
        if (!peer_captured) {
            if (X509* cert = SSL_get1_peer_certificate(ssl)) {
                capture_certificate(cert, info);
                X509_free(cert);
                peer_captured = true;
            }
        }
    }

    std::string describe_failure(std::string_view op, int ssl_err, int saved_errno) {
        capture_peer();
        std::string msg = "TLS " + std::string(op) + " failed for " +
                          (info.host.empty() ? std::string("<unknown>") : info.host) + ": ";
        if (info.verify_result != X509_V_OK) {
            msg += "certificate verification failed (";
            msg += X509_verify_cert_error_string(info.verify_result);
            msg += ", code " + std::to_string(info.verify_result) + ")";
            if (!info.peer_subject_cn.empty()) msg += " [peer CN=" + info.peer_subject_cn + "]";
            const std::string ossl = format_openssl_errors();
            if (!ossl.empty()) msg += " — " + ossl;
            return msg;
        }
        std::string detail_msg = format_openssl_errors();
        if (!detail_msg.empty()) {
            msg += detail_msg;
        } else if (ssl_err == SSL_ERROR_SYSCALL) {
            msg += saved_errno != 0 ? std::strerror(saved_errno) : "unexpected EOF on socket";
        } else if (ssl_err == SSL_ERROR_ZERO_RETURN) {
            msg += "peer sent close_notify before completing operation";
        } else {
            msg += "SSL_get_error=" + std::to_string(ssl_err);
        }
        return msg;
    }
};

TlsSocket::TlsSocket() : impl_(std::make_unique<Impl>()) {}
TlsSocket::~TlsSocket() = default;

bool TlsSocket::valid() const {
    return impl_ && impl_->handshake_done && impl_->ssl && impl_->fd >= 0 && !impl_->fatal_error;
}

const TlsHandshakeInfo& TlsSocket::info() const {
    return impl_->info;
}

std::string runtime_openssl_version() {
    ensure_openssl_initialized();
    const char* v = OpenSSL_version(OPENSSL_VERSION);
    return v ? std::string(v) : std::string("OpenSSL (unknown)");
}

bool TlsSocket::handshake(int fd, std::string_view host, const TlsConfig& config,
                          Clock::time_point deadline, std::string& err) {
    impl_->close();
    impl_->info = TlsHandshakeInfo{};
    impl_->info.attempted = true;
    impl_->fd = fd;  // unconditional ownership transfer

    ensure_openssl_initialized();
    const auto t0 = Clock::now();

    auto fail = [&](std::string msg) {
        impl_->info.handshake_ms =
            std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        impl_->info.error = msg;
        impl_->fatal_error = true;
        err = std::move(msg);
        return false;
    };

    if (fd < 0) return fail("TLS setup failed: invalid socket fd");
    if (host.empty() || host.find('\0') != std::string_view::npos) {
        return fail("TLS setup failed: empty or NUL-containing host");
    }

    std::string verify_name = unbracket_host(host);
    // Strip one trailing root dot (e.g. "example.com." / "127.0.0.1.") before IP
    // classification, SNI (RFC 6066 §3 forbids trailing dot) and host verification.
    if (verify_name.size() > 1 && verify_name.back() == '.') {
        verify_name.pop_back();
    }
    const bool ip_literal = is_ip_literal(verify_name);
    impl_->info.host = verify_name;

    SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) return fail("SSL_CTX_new failed: " + format_openssl_errors());
    impl_->ctx = ctx;

    (void)SSL_CTX_set_options(ctx, SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION);
    const int min_ver = config.min_proto_version > 0 ? config.min_proto_version : TLS1_2_VERSION;
    if (SSL_CTX_ctrl(ctx, SSL_CTRL_SET_MIN_PROTO_VERSION, min_ver, nullptr) != 1) {
        return fail("failed to enforce minimum TLS version: " + format_openssl_errors());
    }

    const int sys_ok = SSL_CTX_set_default_verify_paths(ctx);
    if (!config.extra_ca_file.empty()) {
        const std::string ca = config.extra_ca_file.string();
        if (ca.find('\0') != std::string::npos ||
            SSL_CTX_load_verify_locations(ctx, ca.c_str(), nullptr) != 1) {
            const std::string why = format_openssl_errors();
            return fail("failed to load CA file '" + ca + "'" + (why.empty() ? "" : ": " + why));
        }
    } else if (sys_ok != 1) {
        const std::string why = format_openssl_errors();
        return fail("system CA trust store unavailable (install ca-certificates)" +
                    (why.empty() ? "" : ": " + why));
    }
    ERR_clear_error();

    // Peer certificate verification is mandatory and cannot be disabled. The custom
    // callback calls X509_verify_cert() directly and preserves its result verbatim.
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
    SSL_CTX_set_cert_verify_callback(ctx, &Impl::cert_verify_cb, impl_.get());

    SSL* ssl = SSL_new(ctx);
    if (!ssl) return fail("SSL_new failed: " + format_openssl_errors());
    impl_->ssl = ssl;
    if (SSL_set_fd(ssl, fd) != 1) {
        return fail("SSL_set_fd failed: " + format_openssl_errors());
    }

    if (ip_literal) {
        // Match iPAddress SAN entries (RFC 6125 §6.4 / RFC 9110); never send IP SNI.
        if (X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl), verify_name.c_str()) != 1) {
            return fail("failed to configure IP verification: " + format_openssl_errors());
        }
    } else {
        if (SSL_set1_host(ssl, verify_name.c_str()) != 1) {
            return fail("failed to configure hostname verification: " + format_openssl_errors());
        }
        X509_VERIFY_PARAM_set_hostflags(SSL_get0_param(ssl), X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        if (SSL_ctrl(ssl, SSL_CTRL_SET_TLSEXT_HOSTNAME, TLSEXT_NAMETYPE_host_name,
                     const_cast<char*>(verify_name.c_str())) != 1) {
            return fail("failed to set SNI hostname: " + format_openssl_errors());
        }
        impl_->info.sni_host = verify_name;
    }

    for (;;) {
        if (detail::remaining_ms(deadline) == 0) {
            impl_->capture_peer();
            return fail("TLS handshake timed out");
        }
        ERR_clear_error();
        errno = 0;
        const int rc = SSL_connect(ssl);
        impl_->capture_peer();
        if (rc == 1) break;
        const int saved_errno = errno;
        const int se = SSL_get_error(ssl, rc);
        if (se == SSL_ERROR_WANT_READ) {
            if (!detail::poll_until(fd, POLLIN, deadline, "TLS handshake", err)) {
                return fail(err);
            }
            continue;
        }
        if (se == SSL_ERROR_WANT_WRITE) {
            if (!detail::poll_until(fd, POLLOUT, deadline, "TLS handshake", err)) {
                return fail(err);
            }
            continue;
        }
        return fail(impl_->describe_failure("handshake", se, saved_errno));
    }

    // Fail closed: even if a future backend ignored VERIFY_PEER, require both a
    // verified chain (X509_V_OK) and a presented leaf certificate.
    impl_->capture_peer();
    if (impl_->info.verify_result != X509_V_OK || !impl_->peer_captured) {
        return fail(impl_->describe_failure("post-handshake verification", SSL_ERROR_SSL, 0));
    }

    impl_->info.handshake_ms =
        std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    impl_->info.verified = true;
    impl_->handshake_done = true;
    return true;
}

bool TlsSocket::send_all(std::string_view data, Clock::time_point deadline, std::string& err) {
    if (!valid()) {
        err = "TLS send on unestablished connection";
        return false;
    }
    size_t sent = 0;
    while (sent < data.size()) {
        const size_t chunk = std::min(data.size() - sent, static_cast<size_t>(INT_MAX));
        ERR_clear_error();
        errno = 0;
        const int n = SSL_write(impl_->ssl, data.data() + sent, static_cast<int>(chunk));
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        const int saved_errno = errno;
        const int se = SSL_get_error(impl_->ssl, n);
        if (se == SSL_ERROR_WANT_WRITE) {
            if (!detail::poll_until(impl_->fd, POLLOUT, deadline, "TLS send", err)) return false;
            continue;
        }
        if (se == SSL_ERROR_WANT_READ) {
            if (!detail::poll_until(impl_->fd, POLLIN, deadline, "TLS send", err)) return false;
            continue;
        }
        impl_->fatal_error = true;
        err = impl_->describe_failure("send", se, saved_errno);
        return false;
    }
    return true;
}

int TlsSocket::recv_more(std::vector<uint8_t>& out, Clock::time_point deadline, size_t hard_cap,
                         std::string& err) {
    if (out.size() >= hard_cap) {
        err = "response exceeded size limit";
        return -1;
    }
    if (impl_->eof) return 0;
    if (!valid()) {
        err = "TLS read on unestablished connection";
        return -1;
    }

    uint8_t tmp[16384];
    for (;;) {
        // Never sleep in poll() while OpenSSL still holds decrypted record bytes.
        if (SSL_pending(impl_->ssl) <= 0) {
            if (!detail::poll_until(impl_->fd, POLLIN, deadline, "read", err)) return -1;
        }
        ERR_clear_error();
        errno = 0;
        const int n = SSL_read(impl_->ssl, tmp, static_cast<int>(sizeof(tmp)));
        if (n > 0) {
            out.insert(out.end(), tmp, tmp + n);
            return 1;
        }
        const int saved_errno = errno;
        const int se = SSL_get_error(impl_->ssl, n);
        if (se == SSL_ERROR_ZERO_RETURN) {
            impl_->eof = true;
            return 0;
        }
        if (se == SSL_ERROR_WANT_READ) continue;
        if (se == SSL_ERROR_WANT_WRITE) {
            if (!detail::poll_until(impl_->fd, POLLOUT, deadline, "read", err)) return -1;
            continue;
        }
        // OpenSSL 3.0 reports a missing close_notify as SSL_R_UNEXPECTED_EOF_WHILE_READING
        // (unless SSL_OP_IGNORE_UNEXPECTED_EOF is set). Treat it as transport EOF while
        // recording `unclean_eof`: Content-Length and chunked framing in loader.cpp still
        // reject any truncated message body, matching mainstream browser behavior for
        // close-delimited HTTP/1.1 responses.
        if ((se == SSL_ERROR_SSL && queue_has_unexpected_eof()) ||
            (se == SSL_ERROR_SYSCALL && saved_errno == 0 && ERR_peek_error() == 0)) {
            impl_->info.unclean_eof = true;
            impl_->eof = true;
            ERR_clear_error();
            return 0;
        }
        impl_->fatal_error = true;
        err = impl_->describe_failure("read", se, saved_errno);
        return -1;
    }
}

void TlsSocket::close() noexcept {
    if (impl_) impl_->close();
}

}  // namespace toy::net
