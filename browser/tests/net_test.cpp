#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "test_framework.hpp"
#include "toy/net/document_loader.hpp"
#include "toy/net/loader.hpp"
#include "toy/net/url.hpp"
#include "toy/paint/png.hpp"
#include "toy/style/style_tree.hpp"

using namespace toy;

namespace {

// Builds a valid RFC 1952 gzip member around raw DEFLATE payload from our zlib encoder.
std::vector<uint8_t> make_gzip(std::string_view plain, bool corrupt_crc = false) {
    const std::vector<uint8_t> raw(plain.begin(), plain.end());
    const auto z = paint::zlib_compress(raw);
    if (z.size() < 6) return {};  // 2-byte zlib header + 4-byte Adler32 minimum
    std::vector<uint8_t> gz = {0x1F, 0x8B, 0x08, 0x00, 0, 0, 0, 0, 0x00, 0x03};
    gz.reserve(18 + (z.size() - 6));
    gz.insert(gz.end(), z.begin() + 2, z.end() - 4);  // strip zlib header & Adler32
    uint32_t crc = paint::crc32(raw);
    if (corrupt_crc) crc ^= 1u;
    for (int i = 0; i < 4; ++i) gz.push_back(static_cast<uint8_t>((crc >> (8 * i)) & 0xFF));
    const uint32_t sz = static_cast<uint32_t>(raw.size());
    for (int i = 0; i < 4; ++i) gz.push_back(static_cast<uint8_t>((sz >> (8 * i)) & 0xFF));
    return gz;
}

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(std::string_view tag) {
        static std::atomic<uint64_t> seq{0};
        path = std::filesystem::temp_directory_path() /
               ("toy_net_" + std::string(tag) + "_" + std::to_string(::getpid()) + "_" +
                std::to_string(seq.fetch_add(1)));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    void write(std::string_view rel, std::string_view content) const {
        auto p = path / std::string(rel);
        std::filesystem::create_directories(p.parent_path());
        std::ofstream ofs(p, std::ios::binary);
        ofs << content;
    }
};

// Minimal blocking-per-connection loopback HTTP server on 127.0.0.1:0.
// Routes map request-target -> raw HTTP response (or handler for delays/trickle).
struct Route {
    std::string raw_response;
    int delay_ms = 0;
    int trickle_chunk = 0;  // send N bytes at a time with 1ms pause between writes
};

class LoopbackServer {
public:
    LoopbackServer() {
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

    ~LoopbackServer() {
        stop_.store(true);
        if (thread_.joinable()) thread_.join();
        if (listen_fd_ >= 0) ::close(listen_fd_);
    }

    bool valid() const { return listen_fd_ >= 0; }
    uint16_t port() const { return port_; }
    std::string url(std::string_view path = "/") const {
        return "http://127.0.0.1:" + std::to_string(port_) + std::string(path);
    }
    std::map<std::string, Route> routes;
    std::atomic<int> requests{0};
    std::string last_request;

private:
    void serve() {
        while (!stop_.load()) {
            pollfd pfd{listen_fd_, POLLIN, 0};
            if (::poll(&pfd, 1, 25) <= 0) continue;
            const int cfd = ::accept(listen_fd_, nullptr, nullptr);
            if (cfd < 0) continue;
            handle(cfd);
            ::close(cfd);
        }
    }

    void handle(int cfd) {
        ++requests;
        std::string req;
        char buf[4096];
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (req.find("\r\n\r\n") == std::string::npos) {
            pollfd pfd{cfd, POLLIN, 0};
            if (::poll(&pfd, 1, 50) <= 0) {
                if (std::chrono::steady_clock::now() > deadline || stop_.load()) return;
                continue;
            }
            const ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
            if (n <= 0) return;
            req.append(buf, static_cast<size_t>(n));
        }
        last_request = req;
        const size_t sp1 = req.find(' ');
        const size_t sp2 = sp1 == std::string::npos ? sp1 : req.find(' ', sp1 + 1);
        std::string target = (sp1 != std::string::npos && sp2 != std::string::npos)
                                 ? req.substr(sp1 + 1, sp2 - sp1 - 1)
                                 : "/";
        auto it = routes.find(target);
        std::string resp;
        int delay = 0, trickle = 0;
        if (it != routes.end()) {
            resp = it->second.raw_response;
            delay = it->second.delay_ms;
            trickle = it->second.trickle_chunk;
        } else {
            resp = "HTTP/1.1 404 Not Found\r\nContent-Length: 9\r\nConnection: close\r\n\r\nnot found";
        }
        if (delay > 0) std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        if (stop_.load()) return;
        if (trickle > 0) {
            for (size_t i = 0; i < resp.size(); i += static_cast<size_t>(trickle)) {
                const size_t n = std::min(static_cast<size_t>(trickle), resp.size() - i);
                (void)::send(cfd, resp.data() + i, n, MSG_NOSIGNAL);
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        } else {
            (void)::send(cfd, resp.data(), resp.size(), MSG_NOSIGNAL);
        }
    }

    int listen_fd_ = -1;
    uint16_t port_ = 0;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

std::string http200(std::string_view body, std::string_view extra_headers = "") {
    return "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\n" +
           std::string(extra_headers) + "Connection: close\r\n\r\n" + std::string(body);
}

net::LoadOptions fast_net_opts() {
    net::LoadOptions o;
    o.connect_timeout_ms = 1000;
    o.total_timeout_ms = 2000;
    return o;
}

}  // namespace

TEST_CASE("net: RFC 3986 §5.4 reference resolution official test vectors") {
    const auto base = net::parse_url("http://a/b/c/d;p?q");
    CHECK(base.has_value());
    if (!base) return;
    CHECK_EQ(base->serialize(), "http://a/b/c/d;p?q");

    const std::pair<const char*, const char*> normal[] = {
        {"g:h", nullptr},  // non-special scheme g: unsupported by engine; checked separately below
        {"g", "http://a/b/c/g"},        {"./g", "http://a/b/c/g"},
        {"g/", "http://a/b/c/g/"},      {"/g", "http://a/g"},
        {"//g", "http://g/"},           {"?y", "http://a/b/c/d;p?y"},
        {"g?y", "http://a/b/c/g?y"},    {"#s", "http://a/b/c/d;p?q#s"},
        {"g#s", "http://a/b/c/g#s"},    {"g?y#s", "http://a/b/c/g?y#s"},
        {";x", "http://a/b/c/;x"},      {"g;x", "http://a/b/c/g;x"},
        {"g;x?y#s", "http://a/b/c/g;x?y#s"},
        {"", "http://a/b/c/d;p?q"},     {".", "http://a/b/c/"},
        {"./", "http://a/b/c/"},        {"..", "http://a/b/"},
        {"../", "http://a/b/"},         {"../g", "http://a/b/g"},
        {"../..", "http://a/"},         {"../../", "http://a/"},
        {"../../g", "http://a/g"},
    };
    for (const auto& [ref, want] : normal) {
        if (!want) {
            CHECK(!net::resolve_url(*base, ref).has_value());  // g: scheme rejected
            continue;
        }
        auto r = net::resolve_url(*base, ref);
        CHECK(r.has_value());
        if (r) CHECK_EQ(r->serialize(), want);
    }
    const std::pair<const char*, const char*> abnormal[] = {
        {"../../../g", "http://a/g"},       {"../../../../g", "http://a/g"},
        {"/./g", "http://a/g"},             {"/../g", "http://a/g"},
        {"g.", "http://a/b/c/g."},          {".g", "http://a/b/c/.g"},
        {"g..", "http://a/b/c/g.."},        {"..g", "http://a/b/c/..g"},
        {"./../g", "http://a/b/g"},         {"./g/.", "http://a/b/c/g/"},
        {"g/./h", "http://a/b/c/g/h"},      {"g/../h", "http://a/b/c/h"},
        {"g;x=1/./y", "http://a/b/c/g;x=1/y"},
        {"g;x=1/../y", "http://a/b/c/y"},
        {"g?y/./x", "http://a/b/c/g?y/./x"},
        {"g?y/../x", "http://a/b/c/g?y/../x"},
        {"g#s/./x", "http://a/b/c/g#s/./x"},
        {"g#s/../x", "http://a/b/c/g#s/../x"},
    };
    for (const auto& [ref, want] : abnormal) {
        auto r = net::resolve_url(*base, ref);
        CHECK(r.has_value());
        if (r) CHECK_EQ(r->serialize(), want);
    }
    // WHATWG special-scheme rule: "http:g" against same-scheme base resolves relatively.
    CHECK_EQ(net::resolve_url(*base, "http:g")->serialize(), "http://a/b/c/g");
}

TEST_CASE("net: URL normalization, ports, IPv6, backslashes & percent escapes") {
    auto u = net::parse_url("  HTTP://Example.COM:80/a/./b/../c/%7euser?q=a b#frag ment\r\n");
    CHECK(u.has_value());
    if (u) {
        CHECK_EQ(u->host, "example.com");
        CHECK_EQ(u->port, 0);
        CHECK_EQ(u->effective_port(), 80);
        CHECK_EQ(u->path, "/a/c/~user");  // %7e is unreserved -> decoded
        CHECK_EQ(u->query, "q=a%20b");
        CHECK_EQ(u->fragment, "frag%20ment");
        CHECK_EQ(u->request_target(), "/a/c/~user?q=a%20b");
        CHECK_EQ(u->without_fragment(), "http://example.com/a/c/~user?q=a%20b");
    }
    auto bs = net::parse_url("http:\\\\example.com\\a\\b");
    CHECK(bs.has_value());
    if (bs) CHECK_EQ(bs->serialize(), "http://example.com/a/b");

    auto v6 = net::parse_url("http://[::1]:8080/x");
    CHECK(v6.has_value());
    if (v6) {
        CHECK_EQ(v6->host, "[::1]");
        CHECK_EQ(v6->host_header(), "[::1]:8080");
        CHECK_EQ(v6->effective_port(), 8080);
    }
    auto local = net::parse_url("file://localhost/etc/a%20b.txt");
    CHECK(local.has_value());
    if (local) CHECK_EQ(local->serialize(), "file:///etc/a%20b.txt");

    // %2e variants participate in dot-segment removal; %2F stays encoded in path.
    CHECK_EQ(net::parse_url("http://h/a/%2e%2e/b%2fc")->path, "/b%2Fc");
    CHECK(!net::parse_url("http://user:pass@example.com/").has_value());
    CHECK(!net::parse_url("javascript:alert(1)").has_value());
    CHECK(!net::parse_url("data:text/html,hi").has_value());
    CHECK(!net::parse_url("relative/only.html").has_value());
}

TEST_CASE("net: file:// sandbox blocks .., %2e%2e, symlink escape, NUL & remote hosts") {
    TempDir outside("outside");
    outside.write("secret.txt", "TOP-SECRET");
    TempDir sandbox("sandbox");
    sandbox.write("index.html", "<p>home</p>");
    sandbox.write("sub/index.html", "<p>sub-index</p>");
    sandbox.write("sub/hello world.txt", "spaced");
    std::error_code ec;
    std::filesystem::create_symlink(outside.path / "secret.txt", sandbox.path / "leak.txt", ec);

    net::LoadOptions opts = fast_net_opts();
    opts.file_sandbox_root = sandbox.path;
    net::ResourceLoader loader(opts);
    const std::string prefix = "file://" + sandbox.path.string();

    auto home = loader.fetch(prefix + "/");
    CHECK(home.ok);
    CHECK_EQ(home.body_text(), "<p>home</p>");
    CHECK(home.final_url.path.find("/index.html") != std::string::npos);

    auto sub = loader.fetch(prefix + "/sub");
    CHECK(sub.ok);
    CHECK_EQ(sub.body_text(), "<p>sub-index</p>");

    auto spaced = loader.fetch(prefix + "/sub/hello%20world.txt");
    CHECK(spaced.ok);
    CHECK_EQ(spaced.body_text(), "spaced");

    const std::string outside_url = "file://" + outside.path.string() + "/secret.txt";
    CHECK(!loader.fetch(prefix + "/../" + outside.path.filename().string() + "/secret.txt").ok);
    CHECK(!loader.fetch(prefix + "/%2e%2e/" + outside.path.filename().string() + "/secret.txt").ok);
    CHECK(!loader.fetch(prefix + "/sub/%2E%2e/%2e%2E/" + outside.path.filename().string() + "/secret.txt").ok);
    CHECK(!loader.fetch(outside_url).ok);  // absolute path outside sandbox
    if (!ec) CHECK(!loader.fetch(prefix + "/leak.txt").ok);  // symlink escape blocked
    CHECK(!loader.fetch(prefix + "/sub/hello%00world.txt").ok);
    CHECK(!loader.fetch("file://evil.example/etc/passwd").ok);
    const auto missing = loader.fetch(prefix + "/nope.txt");
    CHECK(!missing.ok);
    CHECK_EQ(missing.status, 404);
}

TEST_CASE("net: gzip / deflate content decoding & decompression bomb cap") {
    const std::string text(50000, 'A');
    const auto gz = make_gzip(text);
    auto dec = net::gunzip(gz, 100000);
    CHECK(dec.has_value());
    if (dec) CHECK_EQ(std::string(dec->begin(), dec->end()), text);

    CHECK(!net::gunzip(make_gzip(text, true), 100000).has_value());  // CRC32 mismatch
    // Decompression bomb cap: 50KB of 'A' compresses to ~60 bytes; cap output at 1000.
    CHECK(!net::gunzip(gz, 1000).has_value());
    CHECK(!net::ResourceLoader::decode_content_encoding(gz, "gzip", 1000).has_value());
    auto ok = net::ResourceLoader::decode_content_encoding(gz, "GZip", 100000);
    CHECK(ok.has_value());

    // gzip with FEXTRA + FNAME + FCOMMENT + FHCRC header flags.
    std::vector<uint8_t> fancy = {0x1F, 0x8B, 0x08, 0x1E, 0, 0, 0, 0, 0, 3};
    fancy.push_back(0x02);
    fancy.push_back(0x00);
    fancy.push_back(0xAA);
    fancy.push_back(0xBB);                       // FEXTRA (len=2)
    for (char c : std::string("a.css\0", 6)) fancy.push_back(static_cast<uint8_t>(c));
    for (char c : std::string("note\0", 5)) fancy.push_back(static_cast<uint8_t>(c));
    const uint16_t hcrc = static_cast<uint16_t>(paint::crc32(fancy) & 0xFFFFu);
    fancy.push_back(static_cast<uint8_t>(hcrc & 0xFF));
    fancy.push_back(static_cast<uint8_t>(hcrc >> 8));
    fancy.insert(fancy.end(), gz.begin() + 10, gz.end());
    auto fdec = net::gunzip(fancy, 100000);
    CHECK(fdec.has_value());
    if (fdec) CHECK_EQ(fdec->size(), text.size());

    // zlib-wrapped deflate.
    const auto z = paint::zlib_compress(std::span<const uint8_t>(
        reinterpret_cast<const uint8_t*>(text.data()), text.size()));
    auto zdec = net::ResourceLoader::decode_content_encoding(z, "deflate", 100000);
    CHECK(zdec.has_value());
    if (zdec) CHECK_EQ(zdec->size(), text.size());
}

TEST_CASE("net: HTTP/1.1 Content-Length, trickled chunked + trailers, 100-continue & gzip") {
    LoopbackServer srv;
    CHECK(srv.valid());
    if (!srv.valid()) return;
    net::ResourceLoader loader(fast_net_opts());

    srv.routes["/plain"] = Route{http200("hello-http", "X-Custom:  v1  \r\nContent-Type: text/plain\r\n")};
    auto plain = loader.fetch(srv.url("/plain"));
    CHECK(plain.ok);
    CHECK_EQ(plain.status, 200);
    CHECK_EQ(plain.body_text(), "hello-http");
    CHECK_EQ(plain.header("x-custom").value_or(""), "v1");
    CHECK(srv.last_request.find("GET /plain HTTP/1.1\r\n") == 0);
    CHECK(srv.last_request.find("Host: 127.0.0.1:" + std::to_string(srv.port()) + "\r\n") !=
          std::string::npos);

    srv.routes["/chunked"] = Route{
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
        "4;ext=1\r\nWiki\r\n5\r\npedia\r\nE\r\n in\r\n\r\nchunks.\r\n0\r\nX-Trailer: yes\r\n\r\n",
        0, 3};  // 3-byte trickle writes exercise incremental state machine
    auto ch = loader.fetch(srv.url("/chunked"));
    CHECK(ch.ok);
    CHECK_EQ(ch.body_text(), "Wikipedia in\r\n\r\nchunks.");

    srv.routes["/continue"] = Route{
        "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 4\r\nConnection: close\r\n\r\ndone"};
    auto cont = loader.fetch(srv.url("/continue"));
    CHECK(cont.ok);
    CHECK_EQ(cont.status, 200);
    CHECK_EQ(cont.body_text(), "done");

    srv.routes["/close"] = Route{"HTTP/1.0 200 OK\r\n\r\nstream-until-eof"};
    auto cls = loader.fetch(srv.url("/close"));
    CHECK(cls.ok);
    CHECK_EQ(cls.body_text(), "stream-until-eof");

    const auto gz = make_gzip("compressed-css-body");
    std::string gz_head = "HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\nContent-Length: " +
                          std::to_string(gz.size()) + "\r\nConnection: close\r\n\r\n";
    srv.routes["/gz"] = Route{gz_head + std::string(gz.begin(), gz.end())};
    auto gzr = loader.fetch(srv.url("/gz"));
    CHECK(gzr.ok);
    CHECK_EQ(gzr.body_text(), "compressed-css-body");
}

TEST_CASE("net: HTTP redirects (chain, loop, cap) & file:// redirect blocking") {
    LoopbackServer srv;
    CHECK(srv.valid());
    if (!srv.valid()) return;
    net::ResourceLoader loader(fast_net_opts());

    srv.routes["/start"] = Route{"HTTP/1.1 302 Found\r\nLocation: /hop/step2\r\nContent-Length: 0\r\n\r\n"};
    srv.routes["/hop/step2"] =
        Route{"HTTP/1.1 301 Moved Permanently\r\nLocation: " + srv.url("/final") +
              "\r\nContent-Length: 0\r\n\r\n"};
    srv.routes["/final"] = Route{http200("landed")};
    auto r = loader.fetch(srv.url("/start"));
    CHECK(r.ok);
    CHECK_EQ(r.body_text(), "landed");
    CHECK_EQ(r.redirect_chain.size(), size_t{2});
    CHECK_EQ(r.final_url.serialize(), srv.url("/final"));
    CHECK_EQ(r.requested_url.serialize(), srv.url("/start"));

    srv.routes["/loop"] = Route{"HTTP/1.1 302 Found\r\nLocation: /loop\r\nContent-Length: 0\r\n\r\n"};
    auto lp = loader.fetch(srv.url("/loop"));
    CHECK(!lp.ok);
    CHECK(lp.error.find("loop") != std::string::npos);

    srv.routes["/c0"] = Route{"HTTP/1.1 302 Found\r\nLocation: /c1\r\nContent-Length: 0\r\n\r\n"};
    srv.routes["/c1"] = Route{"HTTP/1.1 302 Found\r\nLocation: /c2\r\nContent-Length: 0\r\n\r\n"};
    srv.routes["/c2"] = Route{http200("too-far")};
    net::LoadOptions cap_opts = fast_net_opts();
    cap_opts.max_redirects = 1;
    auto capped = net::ResourceLoader(cap_opts).fetch(srv.url("/c0"));
    CHECK(!capped.ok);
    CHECK(capped.error.find("too many redirects") != std::string::npos);

    // Malicious open-redirector attempting to exfiltrate local files MUST be blocked.
    TempDir sandbox("redir");
    sandbox.write("secret.txt", "LOCAL-SECRET");
    net::LoadOptions sec_opts = fast_net_opts();
    sec_opts.file_sandbox_root = sandbox.path;
    srv.routes["/steal"] =
        Route{"HTTP/1.1 302 Found\r\nLocation: file://" + sandbox.path.string() +
              "/secret.txt\r\nContent-Length: 0\r\n\r\n"};
    auto stolen = net::ResourceLoader(sec_opts).fetch(srv.url("/steal"));
    CHECK(!stolen.ok);
    CHECK(stolen.body_text().find("LOCAL-SECRET") == std::string::npos);
    CHECK(stolen.error.find("blocked") != std::string::npos);

    // HTTPS redirect targets are now followed (Phase 10.1); a closed loopback TLS
    // port exercises cross-scheme redirect -> refused TCP without external network.
    const int dead = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in daddr{};
    daddr.sin_family = AF_INET;
    daddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ::bind(dead, reinterpret_cast<sockaddr*>(&daddr), sizeof(daddr));
    socklen_t dlen = sizeof(daddr);
    ::getsockname(dead, reinterpret_cast<sockaddr*>(&daddr), &dlen);
    const uint16_t dead_tls_port = ntohs(daddr.sin_port);
    ::close(dead);
    srv.routes["/tls"] = Route{"HTTP/1.1 302 Found\r\nLocation: https://127.0.0.1:" +
                               std::to_string(dead_tls_port) +
                               "/\r\nContent-Length: 0\r\n\r\n"};
    const auto tls_refused = loader.fetch(srv.url("/tls"));
    CHECK(!tls_refused.ok);
    CHECK(!tls_refused.transport_ok);
    CHECK_EQ(tls_refused.redirect_chain.size(), size_t{1});

    // Disabling https while keeping http enabled blocks upgrade redirects cleanly.
    net::LoadOptions no_https = fast_net_opts();
    no_https.allow_https = false;
    const auto blocked_upgrade = net::ResourceLoader(no_https).fetch(srv.url("/tls"));
    CHECK(!blocked_upgrade.ok);
    CHECK(blocked_upgrade.error.find("allow_https") != std::string::npos);
}

TEST_CASE("net: HTTP timeout, truncation, malformed status & connection refusal") {
    LoopbackServer srv;
    CHECK(srv.valid());
    if (!srv.valid()) return;
    net::LoadOptions opts = fast_net_opts();
    opts.total_timeout_ms = 120;

    srv.routes["/trunc"] = Route{"HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\nshort"};
    auto tr = net::ResourceLoader(fast_net_opts()).fetch(srv.url("/trunc"));
    CHECK(!tr.ok);
    CHECK(tr.error.find("truncated") != std::string::npos);

    srv.routes["/bad"] = Route{"BOGUS/9.9 200 OK\r\n\r\n"};
    CHECK(!net::ResourceLoader(fast_net_opts()).fetch(srv.url("/bad")).ok);

    srv.routes["/badchunk"] =
        Route{"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nZZZ\r\n"};
    CHECK(!net::ResourceLoader(fast_net_opts()).fetch(srv.url("/badchunk")).ok);

    // Bind & close a port so nothing listens on it -> ECONNREFUSED handled cleanly.
    const int s = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ::bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    socklen_t sl = sizeof(addr);
    ::getsockname(s, reinterpret_cast<sockaddr*>(&addr), &sl);
    const uint16_t dead_port = ntohs(addr.sin_port);
    ::close(s);
    auto refused = net::ResourceLoader(fast_net_opts()).fetch("http://127.0.0.1:" + std::to_string(dead_port) + "/");
    CHECK(!refused.ok);
    CHECK(!refused.transport_ok);

    srv.routes["/slow"] = Route{http200("late"), 400};
    const auto t0 = std::chrono::steady_clock::now();
    auto slow = net::ResourceLoader(opts).fetch(srv.url("/slow"));
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0)
                             .count();
    CHECK(!slow.ok);
    CHECK(elapsed >= 80 && elapsed < 350);

}

TEST_CASE("net: DocumentLoader resolves <base>, <link>, <style> & @import order/cycles/media") {
    LoopbackServer srv;
    CHECK(srv.valid());
    if (!srv.valid()) return;

    srv.routes["/index.html"] = Route{http200(R"HTML(<!doctype html>
      <html><head>
        <base href="/app/">
        <link rel="stylesheet" href="css/main.css">
        <link rel="alternate stylesheet" href="alt.css">
        <link rel="stylesheet" href="wide.css" media="(min-width: 500px)">
        <style>@import "inline-imp.css"; .local { margin-top: 7px; }</style>
        <style media="print">@import "print-inline.css";</style>
      </head><body><div id="t" class="box local">hi</div></body></html>)HTML")};
    srv.routes["/app/css/main.css"] = Route{http200(R"CSS(
        @import "../theme/base.css";
        @import "print.css" print;
        @import "loop.css";
        .box { width: 120px; background-color: #111111; }
        p { color: red; }
        @import "late.css";
    )CSS")};
    srv.routes["/app/theme/base.css"] = Route{http200(R"CSS(
        @import "shared.css";
        div { font-size: 20px; }
        .box { background-color: #ff0000; width: 999px; }
    )CSS")};
    srv.routes["/app/theme/shared.css"] = Route{http200(".box { padding-left: 3px; }")};
    srv.routes["/app/css/print.css"] = Route{http200(".box { width: 5px; }")};
    srv.routes["/app/css/loop.css"] = Route{http200(R"CSS(
        @import "main.css";
        @import "../theme/shared.css";
        .box { height: 33px; }
    )CSS")};
    srv.routes["/app/css/late.css"] = Route{http200("p { color: blue; }")};
    srv.routes["/app/inline-imp.css"] = Route{http200(".local { color: rgb(0, 128, 0); }")};
    srv.routes["/app/wide.css"] = Route{http200(".box { border-top-width: 9px; border-top-style: solid; }")};
    srv.routes["/app/alt.css"] = Route{http200(".box { width: 1px; }")};
    srv.routes["/app/print-inline.css"] = Route{http200(".box { padding-left: 77px; }")};

    net::DocumentLoader dl{net::ResourceLoader(fast_net_opts())};
    auto page = dl.load(srv.url("/index.html"));
    CHECK(page.ok);
    CHECK_EQ(page.base_url.serialize(), srv.url("/app/"));
    CHECK_EQ(page.external_sheets.size(), size_t{2});  // main.css + wide.css (alternate skipped)
    CHECK_EQ(page.inline_style_sheets.size(), size_t{2});  // screen <style> + print <style>

    style::StyleContext narrow;
    narrow.viewport_width = 400;
    narrow.viewport_height = 600;
    auto st = page.build_styles(narrow);
    dom::NodeId tid{}, pid{};
    for (dom::NodeId n : page.document.descendants(page.document.root())) {
        const auto tag = page.document.tag_name(n);
        if (page.document.get_attribute(n, "id").value_or("") == "t") tid = n;
        if (tag == "style") pid = n;
    }
    const auto& cs = st[st.style_node_for(tid)].style;
    CHECK_EQ(cs.width, style::Size::px(120.0));   // main.css beats imported base.css (999px)
    CHECK_EQ(cs.background_color, (css::Color{0x11, 0x11, 0x11, 255}));
    CHECK_EQ(cs.height, style::Size::px(33.0));   // loop.css non-cyclic rules still apply
    CHECK_NEAR(cs.font_size, 20.0, 1e-6);
    CHECK_EQ(cs.color, (css::Color{0, 128, 0, 255}));      // <style> @import applied
    CHECK_EQ(cs.margin.top, style::Size::px(7.0));         // <style> own rule after @import
    CHECK_EQ(cs.padding.left, style::Size::px(3.0));       // diamond shared.css; print <style>@import (77px) skipped
    CHECK_EQ(cs.border_width.top, 0.0);                    // (min-width: 500px) false at 400px

    style::StyleContext wide = narrow;
    wide.viewport_width = 800;
    auto st_wide = page.build_styles(wide);
    CHECK_EQ(st_wide[st_wide.style_node_for(tid)].style.border_width.top, 9.0);

    // <style> media="print" containing @import must NOT apply on screen.
    CHECK(!pid.is_null());
    bool saw_cycle = false, saw_late = false;
    for (const auto& line : page.log) {
        if (line.find("cycle") != std::string::npos) saw_cycle = true;
        if (line.find("after non-@import") != std::string::npos) saw_late = true;
    }
    CHECK(saw_cycle);
    CHECK(saw_late);
}

TEST_CASE("net: URL & header prefix fuzz stay crash-free") {
    const auto base = net::parse_url("http://example.com/a/b/c?x=1");
    CHECK(base.has_value());
    const std::string nasty = "http://[::1]:99999/%2e%2e\\..?q=%zz#%41\u00e9\u4e2d\t\n";
    for (size_t i = 0; i <= nasty.size(); ++i) {
        (void)net::parse_url(std::string_view(nasty).substr(0, i), &*base);
        CHECK(true);
    }
    CHECK(!net::gunzip({}, 100).has_value());
    const auto gz = make_gzip("prefix-test");
    for (size_t i = 0; i < gz.size(); ++i) {
        CHECK(!net::gunzip(std::span<const uint8_t>(gz.data(), i), 100).has_value());
    }
}

TEST_CASE("net: User-Agent / Accept-Language overrides & CR/LF header-injection sanitization") {
    LoopbackServer srv;
    CHECK(srv.valid());
    if (!srv.valid()) return;
    srv.routes["/"] = Route{http200("<html><body>ok</body></html>")};

    {
        net::ResourceLoader def{fast_net_opts()};
        auto res = def.fetch(srv.url("/"));
        CHECK(res.ok);
        CHECK(srv.last_request.find("User-Agent: ToyBrowser/0.10 (+cpp20)\r\n") !=
              std::string::npos);
        CHECK(srv.last_request.find("Accept: text/html,application/xhtml+xml,text/css;q=0.9,*/*;q=0.5\r\n") !=
              std::string::npos);
        CHECK(srv.last_request.find("Accept-Language:") == std::string::npos);
    }
    {
        auto opts = fast_net_opts();
        opts.user_agent = "  Mozilla/5.0 (Linux; Android 14) ToyBrowser/1.0 \r\nX-Injected: evil\r\n";
        opts.accept_language = " zh-HK,zh;q=0.9,en;q=0.8\r\nX-Evil-Lang: 1\0 ";
        net::ResourceLoader custom{opts};
        auto res = custom.fetch(srv.url("/"));
        CHECK(res.ok);
        const std::string& req = srv.last_request;
        CHECK(req.find("User-Agent: Mozilla/5.0 (Linux; Android 14) ToyBrowser/1.0 X-Injected: evil\r\n") !=
              std::string::npos);
        CHECK(req.find("Accept-Language: zh-HK,zh;q=0.9,en;q=0.8X-Evil-Lang: 1\r\n") !=
              std::string::npos);
        // CR/LF/NUL stripping must never create a new header line:
        // request-line + Host + User-Agent + Accept + Accept-Language + Accept-Encoding + Connection = 7 lines.
        const size_t hdr_end = req.find("\r\n\r\n");
        CHECK(hdr_end != std::string::npos);
        size_t lines = 0;
        for (size_t p = 0; p < hdr_end;) {
            ++lines;
            const size_t next = req.find("\r\n", p);
            if (next == std::string::npos || next > hdr_end) break;
            p = next + 2;
        }
        CHECK_EQ(lines, size_t{7});
        CHECK(req.find("\r\nX-Injected:") == std::string::npos);
        CHECK(req.find("\r\nX-Evil-Lang:") == std::string::npos);
    }
    {
        auto opts = fast_net_opts();
        opts.user_agent = "\r\n\0 ";
        opts.accept_language = "\r\n";
        net::ResourceLoader blank{opts};
        auto res = blank.fetch(srv.url("/"));
        CHECK(res.ok);
        CHECK(srv.last_request.find("User-Agent: ToyBrowser/0.10 (+cpp20)\r\n") !=
              std::string::npos);
        CHECK(srv.last_request.find("Accept-Language:") == std::string::npos);
    }
}

TEST_CASE("net: repeated <link> fetches are deduplicated across fragments without changing cascade order") {
    LoopbackServer srv;
    CHECK(srv.valid());
    if (!srv.valid()) return;
    srv.routes["/"] = Route{http200(R"HTML(<!doctype html><html><head>
        <link rel="stylesheet" href="/a.css">
        <style>p { color: #00ff00; }</style>
        <link rel="stylesheet" href="/a.css#second">
      </head><body><p id="t">hello</p></body></html>)HTML")};
    srv.routes["/a.css"] =
        Route{http200("p { color: #ff0000; }", "Content-Type: text/css\r\n")};

    net::DocumentLoader dl{net::ResourceLoader(fast_net_opts())};
    auto page = dl.load(srv.url("/"));
    CHECK(page.ok);
    // 1 HTML fetch + 1 CSS fetch (the second <link> differs only by #fragment).
    CHECK_EQ(srv.requests.load(), 2);
    CHECK_EQ(page.external_sheets.size(), size_t{2});

    auto st = page.build_styles();
    dom::NodeId pid{};
    for (dom::NodeId n : page.document.descendants(page.document.root())) {
        if (page.document.tag_name(n) == "p") pid = n;
    }
    CHECK(!pid.is_null());
    // The second <link> sits AFTER <style>green</style>, so red must win in source order.
    CHECK_EQ(st[st.style_node_for(pid)].style.color, (css::Color{255, 0, 0, 255}));
}
