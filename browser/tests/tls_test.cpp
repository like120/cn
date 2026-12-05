// Phase 10.1 — HTTPS / TLS 1.2+ integration tests.
//
// Hermetic loopback coverage uses an ephemeral EC P-256 test PKI generated into a
// per-process temp directory (never committed to git):
//   * untrusted self-signed cert -> explicit verification error, never accepted
//   * trusted private CA + DNS SAN + IP SAN + trailing-dot host + TLS 1.2 / 1.3
//   * trusted chain with WRONG hostname / IP SAN -> rejected
//   * SNI virtual hosting (direct TlsSocket with alternate DNS name)
//   * HTTP framing over TLS (chunked+trailers, 100-continue, gzip, truncation,
//     close-delimited & abrupt EOF without close_notify)
//   * 30x redirects: https->https, http->https, https->http, loop/cap/file:// block
//   * bounded timeouts: stalled TLS handshake & stalled post-handshake body
//   * Tab end-to-end render of local HTTPS page + external HTTPS stylesheet
// Public-internet coverage verifies real stable HTTPS origins against SYSTEM CAs only.
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "../src/net/openssl_abi.hpp"
#include "test_framework.hpp"
#include "toy/browser/tab.hpp"
#include "toy/net/loader.hpp"
#include "toy/net/tls_socket.hpp"
#include "toy/paint/canvas.hpp"
#include "toy/paint/png.hpp"

using namespace toy;

namespace {

using Clock = std::chrono::steady_clock;

bool contains_str(const std::vector<std::string>& v, std::string_view needle) {
    return std::find_if(v.begin(), v.end(), [&](const std::string& s) { return s == needle; }) !=
           v.end();
}

bool any_log_contains(const std::vector<std::string>& v, std::string_view needle) {
    return std::any_of(v.begin(), v.end(), [&](const std::string& s) {
        return s.find(needle) != std::string::npos;
    });
}

void replace_all(std::string& s, std::string_view from, std::string_view to) {
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
}

void sleep_interruptible(int ms, const std::atomic<bool>& stop) {
    const auto end = Clock::now() + std::chrono::milliseconds(ms);
    while (!stop.load() && Clock::now() < end) {
        const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(end - Clock::now()).count();
        std::this_thread::sleep_for(std::chrono::milliseconds(std::clamp<int64_t>(rem, 1, 5)));
    }
}

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(std::string_view tag) {
        static std::atomic<uint64_t> seq{0};
        path = std::filesystem::temp_directory_path() /
               ("toy_tls_" + std::string(tag) + "_" + std::to_string(::getpid()) + "_" +
                std::to_string(seq.fetch_add(1)));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    void write(std::string_view rel, std::string_view content) const {
        std::ofstream ofs(path / std::string(rel), std::ios::binary);
        ofs << content;
    }
};

std::string sh_quote(const std::filesystem::path& p) {
    const std::string s = p.string();
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('\'');
    out += s;
    out.push_back('\'');
    return out;
}

// Generates a short-lived EC P-256 CA and leaf certificates via the system `openssl`
// CLI (fast: ~80 ms total, zero long-lived keys on disk, cleaned up at test exit).
struct TestPki {
    TempDir dir{"pki"};
    std::filesystem::path ca_cert, ca_key;
    std::filesystem::path server_cert, server_key;       // CN=localhost, SAN=DNS:localhost,IP:127.0.0.1
    std::filesystem::path alt_cert, alt_key;             // CN=alt.test, SAN=DNS:alt.test
    std::filesystem::path wrong_cert, wrong_key;         // CN=wrong.invalid, SAN=DNS:wrong.invalid
    std::filesystem::path self_cert, self_key;           // CN=localhost self-signed (untrusted)
    bool ok = false;

    TestPki() {
        namespace fs = std::filesystem;
        ca_cert = dir.path / "ca.pem";
        ca_key = dir.path / "ca.key";
        server_cert = dir.path / "server.pem";
        server_key = dir.path / "server.key";
        alt_cert = dir.path / "alt.pem";
        alt_key = dir.path / "alt.key";
        wrong_cert = dir.path / "wrong.pem";
        wrong_key = dir.path / "wrong.key";
        self_cert = dir.path / "self.pem";
        self_key = dir.path / "self.key";
        const std::string log = sh_quote(dir.path / "openssl.log");

        auto run = [&](const std::string& cmd) {
            const std::string full = cmd + " >> " + log + " 2>&1";
            if (std::system(full.c_str()) != 0) {
                std::ifstream ifs(dir.path / "openssl.log");
                std::string contents((std::istreambuf_iterator<char>(ifs)), {});
                throw std::runtime_error("test PKI generation failed: " + cmd + "\n" + contents);
            }
        };
        const std::string ec = "openssl req -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes";
        run(ec + " -x509 -days 2 -keyout " + sh_quote(ca_key) + " -out " + sh_quote(ca_cert) +
            " -subj '/CN=ToyBrowser Test Root CA/O=ToyBrowser Tests'"
            " -addext 'basicConstraints=critical,CA:TRUE'"
            " -addext 'keyUsage=critical,keyCertSign,cRLSign'");

        auto issue = [&](std::string_view stem, const fs::path& key, const fs::path& cert,
                         std::string_view cn, std::string_view san, int serial) {
            const fs::path csr = dir.path / (std::string(stem) + ".csr");
            const fs::path ext = dir.path / (std::string(stem) + ".ext");
            std::string ext_text(
                "basicConstraints=critical,CA:FALSE\n"
                "keyUsage=critical,digitalSignature\n"
                "extendedKeyUsage=serverAuth\n"
                "subjectAltName=");
            ext_text.append(san);
            ext_text.push_back('\n');
            dir.write(std::string(stem) + ".ext", ext_text);
            run(ec + " -keyout " + sh_quote(key) + " -out " + sh_quote(csr) + " -subj '/CN=" +
                std::string(cn) + "/O=ToyBrowser Loopback'");
            run("openssl x509 -req -in " + sh_quote(csr) + " -CA " + sh_quote(ca_cert) +
                " -CAkey " + sh_quote(ca_key) + " -set_serial " + std::to_string(serial) +
                " -out " + sh_quote(cert) + " -days 2 -extfile " + sh_quote(ext));
        };
        issue("server", server_key, server_cert, "localhost", "DNS:localhost,IP:127.0.0.1", 4097);
        issue("alt", alt_key, alt_cert, "alt.test", "DNS:alt.test", 4098);
        issue("wrong", wrong_key, wrong_cert, "wrong.invalid", "DNS:wrong.invalid", 4099);
        run(ec + " -x509 -days 2 -keyout " + sh_quote(self_key) + " -out " + sh_quote(self_cert) +
            " -subj '/CN=localhost/O=ToyBrowser SelfSigned'"
            " -addext 'basicConstraints=critical,CA:FALSE'"
            " -addext 'subjectAltName=DNS:localhost,IP:127.0.0.1'");
        ok = true;
    }
};

const TestPki& pki() {
    static const TestPki instance;
    return instance;
}

std::string http200(std::string_view body, std::string_view extra_headers = "") {
    std::string out("HTTP/1.1 200 OK\r\nContent-Length: ");
    out += std::to_string(body.size());
    out += "\r\n";
    out.append(extra_headers);
    out += "Connection: close\r\n\r\n";
    out.append(body);
    return out;
}

std::string redirect302(std::string_view location) {
    std::string out("HTTP/1.1 302 Found\r\nLocation: ");
    out.append(location);
    out += "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    return out;
}

struct TlsRoute {
    std::string raw_response;
    int delay_ms = 0;
    int trickle_chunk = 0;
    bool close_without_notify = false;
};

// Loopback TLS server (127.0.0.1:0) backed by system libssl server API, with optional
// SNI virtual-host dispatch and `{SNI}` / `{PROTO}` header placeholders.
class LoopbackTlsServer {
public:
    LoopbackTlsServer(const std::filesystem::path& cert, const std::filesystem::path& key,
                      int min_proto = 0, int max_proto = 0) {
        default_ctx_ = make_ctx(cert, key, min_proto, max_proto);
        if (!default_ctx_) return;
        SSL_CTX_ctrl(default_ctx_, SSL_CTRL_SET_TLSEXT_SERVERNAME_ARG, 0, &sni_arg_);
        SSL_CTX_callback_ctrl(default_ctx_, SSL_CTRL_SET_TLSEXT_SERVERNAME_CB,
                              reinterpret_cast<void (*)(void)>(&LoopbackTlsServer::sni_callback));

        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        int one = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
            ::listen(listen_fd_, 16) != 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            return;
        }
        socklen_t len = sizeof(addr);
        ::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len);
        port_ = ntohs(addr.sin_port);
        thread_ = std::thread([this] { serve(); });
    }

    ~LoopbackTlsServer() {
        stop_.store(true);
        if (thread_.joinable()) thread_.join();
        if (listen_fd_ >= 0) ::close(listen_fd_);
        for (SSL_CTX* c : ctxs_) SSL_CTX_free(c);
        ctxs_.clear();
        ERR_clear_error();
    }

    LoopbackTlsServer(const LoopbackTlsServer&) = delete;
    LoopbackTlsServer& operator=(const LoopbackTlsServer&) = delete;

    bool valid() const { return listen_fd_ >= 0 && default_ctx_ != nullptr; }
    uint16_t port() const { return port_; }
    std::string url(std::string_view host, std::string_view path = "/") const {
        std::string out("https://");
        out.append(host);
        out.push_back(':');
        out += std::to_string(port_);
        out.append(path);
        return out;
    }

    void add_vhost(std::string_view name, const std::filesystem::path& cert,
                   const std::filesystem::path& key) {
        SSL_CTX* c = make_ctx(cert, key, 0, 0);
        if (!c) throw std::runtime_error("failed to create SNI vhost SSL_CTX");
        std::lock_guard<std::mutex> lk(mu_);
        sni_arg_.vhosts[std::string(name)] = c;
    }

    void set_route(std::string_view target, TlsRoute r) {
        std::lock_guard<std::mutex> lk(mu_);
        routes_[std::string(target)] = std::move(r);
    }

    int handshakes() const {
        std::lock_guard<std::mutex> lk(mu_);
        return handshakes_;
    }
    std::string last_sni() const {
        std::lock_guard<std::mutex> lk(mu_);
        return last_sni_;
    }

private:
    struct SniArg {
        std::map<std::string, SSL_CTX*> vhosts;
    };

    static int sni_callback(SSL* ssl, int* al, void* arg) {
        (void)al;
        auto* sa = static_cast<SniArg*>(arg);
        const char* name = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
        if (name && sa) {
            // Called during SSL_accept on the server thread; vhosts are stable while serving.
            auto it = sa->vhosts.find(name);
            if (it != sa->vhosts.end()) SSL_set_SSL_CTX(ssl, it->second);
        }
        return SSL_TLSEXT_ERR_OK;
    }

    SSL_CTX* make_ctx(const std::filesystem::path& cert, const std::filesystem::path& key,
                      int min_proto, int max_proto) {
        OPENSSL_init_ssl(OPENSSL_INIT_LOAD_SSL_STRINGS | OPENSSL_INIT_LOAD_CRYPTO_STRINGS, nullptr);
        SSL_CTX* ctx = SSL_CTX_new(TLS_server_method());
        if (!ctx) return nullptr;
        if (min_proto > 0) SSL_CTX_ctrl(ctx, SSL_CTRL_SET_MIN_PROTO_VERSION, min_proto, nullptr);
        if (max_proto > 0) SSL_CTX_ctrl(ctx, SSL_CTRL_SET_MAX_PROTO_VERSION, max_proto, nullptr);
        const std::string c = cert.string(), k = key.string();
        if (SSL_CTX_use_certificate_chain_file(ctx, c.c_str()) != 1 ||
            SSL_CTX_use_PrivateKey_file(ctx, k.c_str(), SSL_FILETYPE_PEM) != 1 ||
            SSL_CTX_check_private_key(ctx) != 1) {
            SSL_CTX_free(ctx);
            ERR_clear_error();
            return nullptr;
        }
        ctxs_.push_back(ctx);
        return ctx;
    }

    void serve() {
        while (!stop_.load()) {
            pollfd pfd{listen_fd_, POLLIN, 0};
            if (::poll(&pfd, 1, 20) <= 0) continue;
            const int cfd = ::accept(listen_fd_, nullptr, nullptr);
            if (cfd < 0) continue;
            handle(cfd);
            ::close(cfd);
        }
    }

    void handle(int cfd) {
        timeval tv{1, 0};
        ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        ::setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        SSL* ssl = SSL_new(default_ctx_);
        if (!ssl) return;
        SSL_set_fd(ssl, cfd);
        ERR_clear_error();
        if (SSL_accept(ssl) != 1) {
            ERR_clear_error();  // e.g. client rejected our untrusted/wrong cert & sent alert
            SSL_free(ssl);
            return;
        }
        const char* sni_raw = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
        const std::string sni = sni_raw ? sni_raw : "";
        const char* proto_raw = SSL_get_version(ssl);
        const std::string proto = proto_raw ? proto_raw : "";

        std::string req;
        char buf[4096];
        const auto deadline = Clock::now() + std::chrono::milliseconds(1500);
        while (req.find("\r\n\r\n") == std::string::npos && !stop_.load() && Clock::now() < deadline) {
            ERR_clear_error();
            const int n = SSL_read(ssl, buf, sizeof(buf));
            if (n > 0) {
                req.append(buf, static_cast<size_t>(n));
                continue;
            }
            const int se = SSL_get_error(ssl, n);
            if (se != SSL_ERROR_WANT_READ && se != SSL_ERROR_WANT_WRITE) break;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            ++handshakes_;
            last_sni_ = sni;
        }
        ERR_clear_error();
        if (req.find("\r\n\r\n") == std::string::npos) {
            (void)SSL_shutdown(ssl);
            ERR_clear_error();
            SSL_free(ssl);
            return;
        }

        const size_t sp1 = req.find(' ');
        const size_t sp2 = sp1 == std::string::npos ? sp1 : req.find(' ', sp1 + 1);
        const std::string target = (sp1 != std::string::npos && sp2 != std::string::npos)
                                       ? req.substr(sp1 + 1, sp2 - sp1 - 1)
                                       : "/";
        TlsRoute route{http200("not-found")};
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (auto it = routes_.find(target); it != routes_.end()) route = it->second;
        }
        std::string resp = route.raw_response;
        replace_all(resp, "{SNI}", sni.empty() ? "(none)" : sni);
        replace_all(resp, "{PROTO}", proto);

        if (route.delay_ms > 0) sleep_interruptible(route.delay_ms, stop_);
        if (!stop_.load()) {
            if (route.trickle_chunk > 0) {
                for (size_t i = 0; i < resp.size() && !stop_.load(); i += static_cast<size_t>(route.trickle_chunk)) {
                    const size_t n = std::min(static_cast<size_t>(route.trickle_chunk), resp.size() - i);
                    ERR_clear_error();
                    (void)SSL_write(ssl, resp.data() + i, static_cast<int>(n));
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            } else {
                size_t off = 0;
                while (off < resp.size()) {
                    ERR_clear_error();
                    const int n = SSL_write(ssl, resp.data() + off, static_cast<int>(resp.size() - off));
                    if (n <= 0) break;
                    off += static_cast<size_t>(n);
                }
            }
        }
        if (!route.close_without_notify) {
            ERR_clear_error();
            (void)SSL_shutdown(ssl);  // send close_notify; do not block waiting for peer's
            ERR_clear_error();
        }
        SSL_free(ssl);
        ERR_clear_error();
    }

    // Declaration order: ctxs_ declared after sni_arg_ so ctxs_ is destroyed first.
    int listen_fd_ = -1;
    uint16_t port_ = 0;
    std::atomic<bool> stop_{false};
    std::thread thread_;
    mutable std::mutex mu_;
    std::map<std::string, TlsRoute> routes_;
    int handshakes_ = 0;
    std::string last_sni_;
    SniArg sni_arg_;
    std::vector<SSL_CTX*> ctxs_;
    SSL_CTX* default_ctx_ = nullptr;
};

// Minimal plain-TCP loopback server: either answers HTTP via `router`, or (when
// `stall = true`) accepts TCP and sends nothing — exercising TLS handshake timeout.
class MiniPlainServer {
public:
    using Router = std::function<std::string(std::string_view target)>;

    explicit MiniPlainServer(Router router = {}, bool stall = false)
        : router_(std::move(router)), stall_(stall) {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        int one = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        ::listen(listen_fd_, 16);
        socklen_t len = sizeof(addr);
        ::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len);
        port_ = ntohs(addr.sin_port);
        thread_ = std::thread([this] { serve(); });
    }
    ~MiniPlainServer() {
        stop_.store(true);
        if (thread_.joinable()) thread_.join();
        if (listen_fd_ >= 0) ::close(listen_fd_);
    }
    uint16_t port() const { return port_; }
    std::string url(std::string_view path = "/") const {
        std::string out("http://127.0.0.1:");
        out += std::to_string(port_);
        out.append(path);
        return out;
    }

private:
    void serve() {
        while (!stop_.load()) {
            pollfd pfd{listen_fd_, POLLIN, 0};
            if (::poll(&pfd, 1, 20) <= 0) continue;
            const int cfd = ::accept(listen_fd_, nullptr, nullptr);
            if (cfd < 0) continue;
            if (stall_) {
                sleep_interruptible(5000, stop_);
                ::close(cfd);
                continue;
            }
            std::string req;
            char buf[2048];
            const auto deadline = Clock::now() + std::chrono::milliseconds(1000);
            while (req.find("\r\n\r\n") == std::string::npos && !stop_.load() && Clock::now() < deadline) {
                pollfd rp{cfd, POLLIN, 0};
                if (::poll(&rp, 1, 25) <= 0) continue;
                const ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
                if (n <= 0) break;
                req.append(buf, static_cast<size_t>(n));
            }
            const size_t sp1 = req.find(' ');
            const size_t sp2 = sp1 == std::string::npos ? sp1 : req.find(' ', sp1 + 1);
            const std::string target = (sp1 != std::string::npos && sp2 != std::string::npos)
                                           ? req.substr(sp1 + 1, sp2 - sp1 - 1)
                                           : "/";
            const std::string resp = router_ ? router_(target) : http200("plain");
            (void)::send(cfd, resp.data(), resp.size(), MSG_NOSIGNAL);
            ::close(cfd);
        }
    }

    int listen_fd_ = -1;
    uint16_t port_ = 0;
    std::atomic<bool> stop_{false};
    std::thread thread_;
    Router router_;
    bool stall_ = false;
};

int connect_loopback(uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return -1;
    }
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    return fd;
}

net::LoadOptions trusted_opts() {
    net::LoadOptions o;
    o.connect_timeout_ms = 1500;
    o.total_timeout_ms = 3000;
    o.ca_file = pki().ca_cert;
    return o;
}

std::vector<uint8_t> make_gzip_bytes(std::string_view plain) {
    const std::vector<uint8_t> raw(plain.begin(), plain.end());
    const auto z = paint::zlib_compress(raw);
    if (z.size() < 6) return {};  // 2-byte zlib header + 4-byte Adler32 minimum
    std::vector<uint8_t> gz = {0x1F, 0x8B, 0x08, 0x00, 0, 0, 0, 0, 0x00, 0x03};
    gz.reserve(18 + (z.size() - 6));
    gz.insert(gz.end(), z.begin() + 2, z.end() - 4);
    const uint32_t crc = paint::crc32(raw);
    for (int i = 0; i < 4; ++i) gz.push_back(static_cast<uint8_t>((crc >> (8 * i)) & 0xFF));
    const uint32_t sz = static_cast<uint32_t>(raw.size());
    for (int i = 0; i < 4; ++i) gz.push_back(static_cast<uint8_t>((sz >> (8 * i)) & 0xFF));
    return gz;
}

int64_t elapsed_ms(Clock::time_point t0) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();
}

}  // namespace

TEST_CASE("tls: untrusted self-signed cert is rejected explicitly (never silently accepted)") {
    const auto& k = pki();
    LoopbackTlsServer srv(k.self_cert, k.self_key);
    CHECK(srv.valid());
    if (!srv.valid()) return;

    net::LoadOptions sys_only = trusted_opts();
    sys_only.ca_file.clear();  // OS trust store ONLY
    auto r = net::ResourceLoader(sys_only).fetch(srv.url("localhost", "/"));
    CHECK(!r.ok);
    CHECK(!r.transport_ok);
    CHECK_EQ(r.status, 0);
    CHECK(r.error.find("certificate verification failed") != std::string::npos);
    CHECK(r.error.find("self-signed certificate") != std::string::npos);
    const net::TlsHandshakeInfo* t = r.last_tls();
    CHECK(t != nullptr);
    if (t) {
        CHECK(!t->verified);
        CHECK_EQ(t->verify_result, 18L);  // X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT
        CHECK_EQ(t->peer_subject_cn, "localhost");
        CHECK_EQ(t->sni_host, "localhost");
        CHECK(t->protocol_version.rfind("TLSv1.", 0) == 0);
        CHECK(!t->cipher_suite.empty());
        CHECK(t->summary().find("verified=no") != std::string::npos);
    }

    // Supplying an unrelated CA bundle must NOT rescue an untrusted self-signed cert.
    auto r2 = net::ResourceLoader(trusted_opts()).fetch(srv.url("127.0.0.1", "/"));
    CHECK(!r2.ok);
    CHECK(!r2.transport_ok);
    CHECK(r2.error.find("self-signed certificate") != std::string::npos);
}

TEST_CASE("tls: private-CA loopback HTTPS verifies SNI, SANs & negotiates TLS 1.3 and 1.2") {
    const auto& k = pki();
    LoopbackTlsServer srv(k.server_cert, k.server_key);
    CHECK(srv.valid());
    if (!srv.valid()) return;
    srv.set_route("/ok", TlsRoute{http200("hello-tls", "X-Observed-Sni: {SNI}\r\nX-Observed-Proto: {PROTO}\r\n")});

    // Test CA is not in the OS trust store -> fails closed without ca_file.
    net::LoadOptions sys_only = trusted_opts();
    sys_only.ca_file.clear();
    auto untrusted = net::ResourceLoader(sys_only).fetch(srv.url("localhost", "/ok"));
    CHECK(!untrusted.ok);
    CHECK(untrusted.error.find("unable to get local issuer certificate") != std::string::npos);

    net::ResourceLoader loader(trusted_opts());
    auto r = loader.fetch(srv.url("localhost", "/ok"));
    CHECK(r.ok);
    CHECK_EQ(r.body_text(), "hello-tls");
    CHECK_EQ(r.header("x-observed-sni").value_or(""), "localhost");
    const auto* t = r.last_tls();
    CHECK(t != nullptr);
    if (t) {
        CHECK(t->verified);
        CHECK(t->ok());
        CHECK_EQ(t->verify_result, 0L);
        CHECK_EQ(t->protocol_version, "TLSv1.3");
        CHECK(!t->cipher_suite.empty());
        CHECK_EQ(t->sni_host, "localhost");
        CHECK_EQ(t->peer_subject_cn, "localhost");
        CHECK_EQ(t->peer_issuer_cn, "ToyBrowser Test Root CA");
        CHECK(contains_str(t->peer_dns_names, "localhost"));
        CHECK(contains_str(t->peer_ip_addresses, "127.0.0.1"));
        CHECK(t->handshake_ms >= 0.0);
    }

    // Trailing root dot in URL host: SNI strips the dot (RFC 6066 §3), Host check passes.
    auto dot = loader.fetch(srv.url("localhost.", "/ok"));
    CHECK(dot.ok);
    CHECK_EQ(dot.header("x-observed-sni").value_or(""), "localhost");

    // TLS 1.2-only server endpoint.
    LoopbackTlsServer srv12(k.server_cert, k.server_key, TLS1_2_VERSION, TLS1_2_VERSION);
    CHECK(srv12.valid());
    srv12.set_route("/ok", TlsRoute{http200("tls12-body")});
    auto r12 = loader.fetch(srv12.url("localhost", "/ok"));
    CHECK(r12.ok);
    CHECK_EQ(r12.body_text(), "tls12-body");
    CHECK(r12.last_tls() != nullptr);
    if (r12.last_tls()) {
        CHECK_EQ(r12.last_tls()->protocol_version, "TLSv1.2");
        CHECK(r12.last_tls()->verified);
    }
}

TEST_CASE("tls: wrong hostname / IP SAN rejected with trusted chain; IP literal verified without SNI") {
    const auto& k = pki();
    LoopbackTlsServer wrong(k.wrong_cert, k.wrong_key);
    CHECK(wrong.valid());
    if (!wrong.valid()) return;
    wrong.set_route("/", TlsRoute{http200("should-never-be-read")});
    net::ResourceLoader loader(trusted_opts());

    auto host_mm = loader.fetch(wrong.url("localhost", "/"));
    CHECK(!host_mm.ok);
    CHECK(host_mm.error.find("hostname mismatch") != std::string::npos);
    CHECK(host_mm.last_tls() != nullptr);
    if (host_mm.last_tls()) {
        CHECK_EQ(host_mm.last_tls()->verify_result, 62L);  // X509_V_ERR_HOSTNAME_MISMATCH
        CHECK_EQ(host_mm.last_tls()->peer_subject_cn, "wrong.invalid");
    }

    auto ip_mm = loader.fetch(wrong.url("127.0.0.1", "/"));
    CHECK(!ip_mm.ok);
    CHECK(ip_mm.error.find("IP address mismatch") != std::string::npos);
    CHECK(ip_mm.last_tls() != nullptr);
    if (ip_mm.last_tls()) CHECK_EQ(ip_mm.last_tls()->verify_result, 64L);  // X509_V_ERR_IP_ADDRESS_MISMATCH

    // Correct cert carries iPAddress SAN 127.0.0.1 -> succeeds, and NO SNI is sent (RFC 6066 §3).
    LoopbackTlsServer good(k.server_cert, k.server_key);
    CHECK(good.valid());
    good.set_route("/ip", TlsRoute{http200("ip-ok", "X-Observed-Sni: {SNI}\r\n")});
    auto ip_ok = loader.fetch(good.url("127.0.0.1", "/ip"));
    CHECK(ip_ok.ok);
    CHECK_EQ(ip_ok.body_text(), "ip-ok");
    CHECK_EQ(ip_ok.header("x-observed-sni").value_or(""), "(none)");
    CHECK(ip_ok.last_tls() != nullptr);
    if (ip_ok.last_tls()) {
        CHECK(ip_ok.last_tls()->verified);
        CHECK(ip_ok.last_tls()->sni_host.empty());
    }
}

TEST_CASE("tls: SNI virtual hosting selects alt.test cert via direct TlsSocket") {
    const auto& k = pki();
    LoopbackTlsServer srv(k.server_cert, k.server_key);
    CHECK(srv.valid());
    if (!srv.valid()) return;
    srv.add_vhost("alt.test", k.alt_cert, k.alt_key);
    srv.set_route("/sni", TlsRoute{http200("vhost-body", "X-Observed-Sni: {SNI}\r\n")});

    net::TlsConfig cfg;
    cfg.extra_ca_file = k.ca_cert;
    std::string err;
    {
        net::TlsSocket tls;
        const auto deadline = Clock::now() + std::chrono::milliseconds(2000);
        CHECK(tls.handshake(connect_loopback(srv.port()), "alt.test", cfg, deadline, err));
        CHECK(tls.valid());
        CHECK_EQ(tls.info().peer_subject_cn, "alt.test");
        CHECK_EQ(tls.info().sni_host, "alt.test");
        CHECK(contains_str(tls.info().peer_dns_names, "alt.test"));
        CHECK(tls.send_all("GET /sni HTTP/1.1\r\nHost: alt.test\r\nConnection: close\r\n\r\n",
                           deadline, err));
        std::vector<uint8_t> raw;
        while (tls.recv_more(raw, deadline, 65536, err) > 0) {
        }
        CHECK(err.empty());
        const std::string text(raw.begin(), raw.end());
        CHECK(text.find("X-Observed-Sni: alt.test\r\n") != std::string::npos);
        CHECK(text.find("vhost-body") != std::string::npos);
    }
    CHECK_EQ(srv.last_sni(), "alt.test");

    // Unknown SNI keeps default cert (CN=localhost) -> hostname verification rejects "other.test".
    net::TlsSocket bad;
    const auto deadline = Clock::now() + std::chrono::milliseconds(2000);
    CHECK(!bad.handshake(connect_loopback(srv.port()), "other.test", cfg, deadline, err));
    CHECK(err.find("hostname mismatch") != std::string::npos);
    CHECK_EQ(bad.info().peer_subject_cn, "localhost");
}

TEST_CASE("tls: HTTP framing over TLS — chunked+trailers, 100-continue, gzip, truncation & unclean EOF") {
    const auto& k = pki();
    LoopbackTlsServer srv(k.server_cert, k.server_key);
    CHECK(srv.valid());
    if (!srv.valid()) return;
    net::ResourceLoader loader(trusted_opts());

    srv.set_route("/chunked", TlsRoute{
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
        "4;ext=1\r\nTLS-\r\n7\r\nchunked\r\n0\r\nX-Trailer: done\r\n\r\n",
        0, 3});
    auto ch = loader.fetch(srv.url("localhost", "/chunked"));
    CHECK(ch.ok);
    CHECK_EQ(ch.body_text(), "TLS-chunked");

    srv.set_route("/continue", TlsRoute{
        "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 4\r\nConnection: close\r\n\r\ndone"});
    auto cont = loader.fetch(srv.url("localhost", "/continue"));
    CHECK(cont.ok);
    CHECK_EQ(cont.body_text(), "done");

    const auto gz = make_gzip_bytes("gzip-over-tls");
    std::string gz_resp = "HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\nContent-Length: " +
                          std::to_string(gz.size()) + "\r\nConnection: close\r\n\r\n" +
                          std::string(gz.begin(), gz.end());
    srv.set_route("/gz", TlsRoute{std::move(gz_resp)});
    auto gzr = loader.fetch(srv.url("localhost", "/gz"));
    CHECK(gzr.ok);
    CHECK_EQ(gzr.body_text(), "gzip-over-tls");

    srv.set_route("/close", TlsRoute{"HTTP/1.0 200 OK\r\n\r\neof-framed-tls"});
    auto cls = loader.fetch(srv.url("localhost", "/close"));
    CHECK(cls.ok);
    CHECK_EQ(cls.body_text(), "eof-framed-tls");

    // Clean close_notify with short body -> truncation error.
    srv.set_route("/trunc", TlsRoute{"HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\nshort"});
    auto tr = loader.fetch(srv.url("localhost", "/trunc"));
    CHECK(!tr.ok);
    CHECK(tr.error.find("truncated") != std::string::npos);

    // Abrupt TCP FIN without close_notify: unclean EOF is recorded, and Content-Length
    // truncation is STILL rejected (treating missing close_notify as EOF never bypasses framing).
    srv.set_route("/abrupt", TlsRoute{
        "HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\nshort", 0, 0, true});
    auto ab = loader.fetch(srv.url("localhost", "/abrupt"));
    CHECK(!ab.ok);
    CHECK(ab.error.find("truncated") != std::string::npos);
    CHECK(ab.last_tls() != nullptr);
    if (ab.last_tls()) {
        CHECK(ab.last_tls()->verified);
        CHECK(ab.last_tls()->unclean_eof);
    }

    // Body-size cap applies identically over TLS.
    net::LoadOptions tiny = trusted_opts();
    tiny.max_body_bytes = 8;
    srv.set_route("/big", TlsRoute{http200(std::string(4096, 'X'))});
    auto big = net::ResourceLoader(tiny).fetch(srv.url("localhost", "/big"));
    CHECK(!big.ok);
    CHECK(big.error.find("size limit") != std::string::npos);
}

TEST_CASE("tls: 30x redirects across https/http schemes + loop, hop cap, policy & file:// blocking") {
    const auto& k = pki();
    LoopbackTlsServer tls(k.server_cert, k.server_key);
    CHECK(tls.valid());
    if (!tls.valid()) return;
    net::ResourceLoader loader(trusted_opts());

    tls.set_route("/start", TlsRoute{redirect302("/hop2")});
    tls.set_route("/hop2", TlsRoute{"HTTP/1.1 301 Moved Permanently\r\nLocation: " +
                                    tls.url("localhost", "/final") +
                                    "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"});
    tls.set_route("/final", TlsRoute{http200("landed-tls")});
    auto r = loader.fetch(tls.url("localhost", "/start"));
    CHECK(r.ok);
    CHECK_EQ(r.body_text(), "landed-tls");
    CHECK_EQ(r.redirect_chain.size(), size_t{2});
    CHECK_EQ(r.tls_handshakes.size(), size_t{3});  // 3 verified HTTPS hops
    for (const auto& h : r.tls_handshakes) CHECK(h.verified);
    CHECK_EQ(r.final_url.serialize(), tls.url("localhost", "/final"));

    tls.set_route("/loop", TlsRoute{redirect302("/loop")});
    auto lp = loader.fetch(tls.url("localhost", "/loop"));
    CHECK(!lp.ok);
    CHECK(lp.error.find("redirect loop detected") != std::string::npos);
    CHECK_EQ(lp.tls_handshakes.size(), size_t{1});

    tls.set_route("/c0", TlsRoute{redirect302("/c1")});
    tls.set_route("/c1", TlsRoute{redirect302("/c2")});
    tls.set_route("/c2", TlsRoute{http200("too-far")});
    net::LoadOptions cap1 = trusted_opts();
    cap1.max_redirects = 1;
    auto capped = net::ResourceLoader(cap1).fetch(tls.url("localhost", "/c0"));
    CHECK(!capped.ok);
    CHECK(capped.error.find("too many redirects") != std::string::npos);
    CHECK_EQ(capped.tls_handshakes.size(), size_t{2});

    // HTTPS open-redirector attempting local file theft must stay blocked.
    TempDir sb("tls_redir");
    sb.write("secret.txt", "TLS-LOCAL-SECRET");
    tls.set_route("/steal", TlsRoute{redirect302("file://" + sb.path.string() + "/secret.txt")});
    auto stolen = loader.fetch(tls.url("localhost", "/steal"));
    CHECK(!stolen.ok);
    CHECK(stolen.error.find("blocked") != std::string::npos);
    CHECK(stolen.body_text().find("TLS-LOCAL-SECRET") == std::string::npos);

    // Cross-scheme: https -> http and http -> https.
    MiniPlainServer plain([&](std::string_view target) -> std::string {
        if (target == "/to-https") return redirect302(tls.url("localhost", "/final"));
        return http200("plain-final");
    });
    tls.set_route("/to-http", TlsRoute{redirect302(plain.url("/plain"))});
    auto down = loader.fetch(tls.url("localhost", "/to-http"));
    CHECK(down.ok);
    CHECK_EQ(down.body_text(), "plain-final");
    CHECK_EQ(down.tls_handshakes.size(), size_t{1});

    auto up = loader.fetch(plain.url("/to-https"));
    CHECK(up.ok);
    CHECK_EQ(up.body_text(), "landed-tls");
    CHECK_EQ(up.tls_handshakes.size(), size_t{1});
    CHECK(up.last_tls() && up.last_tls()->verified);

    net::LoadOptions https_only = trusted_opts();
    https_only.allow_http = false;
    auto blocked_down = net::ResourceLoader(https_only).fetch(tls.url("localhost", "/to-http"));
    CHECK(!blocked_down.ok);
    CHECK(blocked_down.error.find("allow_http") != std::string::npos);
}

TEST_CASE("tls: bounded timeouts — stalled TLS handshake, stalled body & connect timeout cap") {
    // 1. TCP connects, but server never sends ServerHello -> TLS handshake timeout.
    MiniPlainServer stalled({}, true);
    net::LoadOptions hs_opts = trusted_opts();
    hs_opts.connect_timeout_ms = 1000;
    hs_opts.total_timeout_ms = 150;
    const auto t0 = Clock::now();
    auto hs = net::ResourceLoader(hs_opts).fetch(
        "https://127.0.0.1:" + std::to_string(stalled.port()) + "/");
    const auto hs_ms = elapsed_ms(t0);
    CHECK(!hs.ok);
    CHECK(hs.error.find("TLS handshake timed out") != std::string::npos);
    CHECK(hs_ms >= 110 && hs_ms < 900);
    CHECK(hs.last_tls() != nullptr && !hs.last_tls()->verified);

    // 2. TLS handshake completes, then server delays HTTP response past total_timeout_ms.
    const auto& k = pki();
    LoopbackTlsServer slow_srv(k.server_cert, k.server_key);
    CHECK(slow_srv.valid());
    slow_srv.set_route("/slow", TlsRoute{http200("late"), 500});
    net::LoadOptions body_opts = trusted_opts();
    body_opts.total_timeout_ms = 130;
    const auto t1 = Clock::now();
    auto slow = net::ResourceLoader(body_opts).fetch(slow_srv.url("localhost", "/slow"));
    const auto body_ms = elapsed_ms(t1);
    CHECK(!slow.ok);
    CHECK(slow.error.find("read timed out") != std::string::npos);
    CHECK(body_ms >= 100 && body_ms < 700);
    CHECK(slow.last_tls() != nullptr && slow.last_tls()->verified);

    // 3. Non-routable TEST-NET-1 address: connect_timeout_ms strictly caps total wait even
    // when total_timeout_ms is much larger (immediate ENETUNREACH/EHOSTUNREACH also passes).
    net::LoadOptions conn_opts = trusted_opts();
    conn_opts.connect_timeout_ms = 120;
    conn_opts.total_timeout_ms = 5000;
    const auto t2 = Clock::now();
    auto conn = net::ResourceLoader(conn_opts).fetch("https://192.0.2.1:443/");
    const auto conn_ms = elapsed_ms(t2);
    CHECK(!conn.ok);
    CHECK(conn_ms < 1200);
}

TEST_CASE("tls: Tab renders local HTTPS page + external HTTPS stylesheet (and fails closed w/o CA)") {
    const auto& k = pki();
    LoopbackTlsServer srv(k.server_cert, k.server_key);
    CHECK(srv.valid());
    if (!srv.valid()) return;
    srv.set_route("/index.html", TlsRoute{http200(
        "<!doctype html><html><head><title>TLS Tab</title>"
        "<link rel=\"stylesheet\" href=\"/app.css\"></head>"
        "<body><div id=\"box\">secure</div></body></html>",
        "Content-Type: text/html\r\n")});
    srv.set_route("/app.css", TlsRoute{http200(
        "html, body { margin: 0; padding: 0; background-color: #ffffff; }"
        "#box { width: 120px; height: 80px; background-color: rgb(0, 160, 60); color: #ffffff; }",
        "Content-Type: text/css\r\n")});

    browser::TabOptions topts;
    topts.viewport_width = 320;
    topts.viewport_height = 200;
    topts.execute_scripts = false;
    topts.load_options = trusted_opts();
    browser::Tab tab(topts);
    CHECK(tab.navigate(srv.url("localhost", "/index.html")));
    CHECK_EQ(tab.title(), "TLS Tab");
    CHECK(any_log_contains(tab.load_log(), "doc: tls TLSv1."));
    CHECK(any_log_contains(tab.load_log(), "verified=yes CN=localhost"));
    CHECK(any_log_contains(tab.load_log(), "css: tls TLSv1."));
    auto bmp = tab.render();
    CHECK(!bmp.empty());
    const auto px = bmp.sample_straight(10, 60);  // below the text baseline inside #box
    CHECK_EQ(px.r, 0);
    CHECK_EQ(px.g, 160);
    CHECK_EQ(px.b, 60);

    // Without trusting the private CA, navigation fails closed with an explicit error.
    browser::TabOptions untrusted_opts = topts;
    untrusted_opts.load_options.ca_file.clear();
    browser::Tab bad_tab(untrusted_opts);
    CHECK(!bad_tab.navigate(srv.url("localhost", "/index.html")));
    CHECK(!bad_tab.page_errors().empty());
    if (!bad_tab.page_errors().empty()) {
        CHECK(bad_tab.page_errors().front().find("certificate verification failed") !=
              std::string::npos);
    }
}

TEST_CASE("tls: real public HTTPS endpoints verify against system CAs (no custom CA)") {
    net::LoadOptions pub;
    pub.ca_file.clear();  // strictly OS trust store
    pub.connect_timeout_ms = 8000;
    pub.total_timeout_ms = 15000;
    net::ResourceLoader loader(pub);

    auto gh = loader.fetch("https://github.com/");
    CHECK(gh.ok);
    CHECK_EQ(gh.status, 200);
    const auto* gt = gh.last_tls();
    CHECK(gt != nullptr);
    if (gt) {
        CHECK(gt->verified);
        CHECK_EQ(gt->verify_result, 0L);
        CHECK_EQ(gt->sni_host, "github.com");
        CHECK(gt->protocol_version == "TLSv1.3" || gt->protocol_version == "TLSv1.2");
        CHECK(!gt->cipher_suite.empty());
        CHECK(!gt->peer_subject_cn.empty());
        CHECK(contains_str(gt->peer_dns_names, "github.com") ||
              contains_str(gt->peer_dns_names, "*.github.com"));
        std::cout << "  [public-tls] " << gt->summary() << "\n";
    }
    CHECK(gh.body_text().find("<html") != std::string_view::npos ||
          gh.body_text().find("<!DOCTYPE html") != std::string_view::npos);

    // Second independent origin (Cloudflare edge negotiates TLS 1.2 ECDHE-ECDSA-CHACHA20-POLY1305).
    auto npm = loader.fetch("https://registry.npmjs.org/");
    CHECK(npm.ok);
    CHECK_EQ(npm.status, 200);
    CHECK_EQ(npm.body_text(), "{}");
    const auto* nt = npm.last_tls();
    CHECK(nt != nullptr);
    if (nt) {
        CHECK(nt->verified);
        CHECK_EQ(nt->verify_result, 0L);
        CHECK_EQ(nt->sni_host, "registry.npmjs.org");
        CHECK(nt->protocol_version == "TLSv1.2" || nt->protocol_version == "TLSv1.3");
        std::cout << "  [public-tls] " << nt->summary() << "\n";
    }
    CHECK(net::runtime_openssl_version().find("OpenSSL") != std::string::npos);
}
