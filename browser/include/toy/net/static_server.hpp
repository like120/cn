// Phase 7 — Loopback-only static HTTP/1.1 site server for demos & browser sessions.
//
// Binds 127.0.0.1 on an ephemeral port (port 0). Serves in-memory routes with
// Content-Length, optional pre-compressed gzip bodies, and 301/302 redirects.
// Never binds non-loopback interfaces; each connection sends `Connection: close`.
#pragma once

#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "toy/net/url.hpp"

namespace toy::net {

class StaticSiteServer {
public:
    StaticSiteServer() = default;
    ~StaticSiteServer();
    StaticSiteServer(const StaticSiteServer&) = delete;
    StaticSiteServer& operator=(const StaticSiteServer&) = delete;

    void add_page(std::string path, std::string content_type, std::string body);
    void add_gzip_page(std::string path, std::string content_type, std::string plain_body);
    void add_redirect(std::string from_path, std::string to_location, int status = 302);

    bool start();
    void stop();
    uint16_t port() const { return port_; }
    std::string origin() const { return "http://127.0.0.1:" + std::to_string(port_); }
    std::string url(std::string_view path = "/") const { return origin() + std::string(path); }
    Url base_url(std::string_view path = "/") const;

private:
    struct Entry {
        int status = 200;
        std::string content_type = "text/html; charset=utf-8";
        std::string location;
        bool gzip = false;
        std::vector<uint8_t> body;
    };
    void serve_loop();
    void handle_client(int fd);

    int listen_fd_ = -1;
    uint16_t port_ = 0;
    bool running_ = false;
    std::thread thread_;
    std::mutex mu_;
    std::map<std::string, Entry> routes_;
};

}  // namespace toy::net
