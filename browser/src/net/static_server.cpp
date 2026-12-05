#include "toy/net/static_server.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstring>

#include "toy/net/loader.hpp"
#include "toy/paint/png.hpp"

namespace toy::net {

StaticSiteServer::~StaticSiteServer() { stop(); }

void StaticSiteServer::add_page(std::string path, std::string content_type, std::string body) {
    Entry e;
    e.content_type = std::move(content_type);
    e.body.assign(body.begin(), body.end());
    std::lock_guard<std::mutex> lk(mu_);
    routes_[std::move(path)] = std::move(e);
}

void StaticSiteServer::add_gzip_page(std::string path, std::string content_type,
                                     std::string plain_body) {
    const std::vector<uint8_t> raw(plain_body.begin(), plain_body.end());
    const auto z = paint::zlib_compress(raw);
    Entry e;
    e.content_type = std::move(content_type);
    e.gzip = true;
    e.body = {0x1F, 0x8B, 0x08, 0x00, 0, 0, 0, 0, 0x00, 0x03};
    e.body.insert(e.body.end(), z.begin() + 2, z.end() - 4);
    const uint32_t crc = paint::crc32(raw);
    for (int i = 0; i < 4; ++i) e.body.push_back(static_cast<uint8_t>((crc >> (8 * i)) & 0xFF));
    const uint32_t sz = static_cast<uint32_t>(raw.size());
    for (int i = 0; i < 4; ++i) e.body.push_back(static_cast<uint8_t>((sz >> (8 * i)) & 0xFF));
    std::lock_guard<std::mutex> lk(mu_);
    routes_[std::move(path)] = std::move(e);
}

void StaticSiteServer::add_redirect(std::string from_path, std::string to_location, int status) {
    Entry e;
    e.status = status;
    e.location = std::move(to_location);
    std::lock_guard<std::mutex> lk(mu_);
    routes_[std::move(from_path)] = std::move(e);
}

bool StaticSiteServer::start() {
    if (running_) return true;
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(fd, 16) != 0) {
        ::close(fd);
        return false;
    }
    socklen_t sl = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &sl) != 0) {
        ::close(fd);
        return false;
    }
    listen_fd_ = fd;
    port_ = ntohs(addr.sin_port);
    running_ = true;
    thread_ = std::thread([this] { serve_loop(); });
    return true;
}

void StaticSiteServer::stop() {
    if (!running_) return;
    running_ = false;
    if (listen_fd_ >= 0) {
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    if (thread_.joinable()) thread_.join();
}

Url StaticSiteServer::base_url(std::string_view path) const {
    return parse_url(url(path)).value_or(Url{});
}

void StaticSiteServer::serve_loop() {
    while (running_) {
        pollfd pfd{listen_fd_, POLLIN, 0};
        const int pr = ::poll(&pfd, 1, 25);
        if (pr <= 0) continue;
        const int cfd = ::accept(listen_fd_, nullptr, nullptr);
        if (cfd < 0) continue;
        handle_client(cfd);
        ::close(cfd);
    }
}

void StaticSiteServer::handle_client(int fd) {
    std::string req;
    char buf[4096];
    while (req.find("\r\n\r\n") == std::string::npos && req.size() < 32768) {
        pollfd pfd{fd, POLLIN, 0};
        if (::poll(&pfd, 1, 2000) <= 0) return;
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) return;
        req.append(buf, static_cast<size_t>(n));
    }
    const size_t sp1 = req.find(' ');
    const size_t sp2 = sp1 == std::string::npos ? sp1 : req.find(' ', sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos) return;
    const std::string method = req.substr(0, sp1);
    std::string target = req.substr(sp1 + 1, sp2 - sp1 - 1);
    const size_t q = target.find('?');
    if (q != std::string::npos) target.resize(q);

    Entry entry;
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (auto it = routes_.find(target); it != routes_.end()) {
            entry = it->second;
            found = true;
        }
    }
    std::string head;
    if (!found) {
        static constexpr std::string_view k404 = "404 Not Found";
        head = "HTTP/1.1 404 Not Found\r\nContent-Type: text/plain\r\nContent-Length: " +
               std::to_string(k404.size()) + "\r\nConnection: close\r\n\r\n";
        head += k404;
    } else if (entry.status >= 300 && entry.status < 400) {
        head = "HTTP/1.1 " + std::to_string(entry.status) + " Found\r\nLocation: " + entry.location +
               "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    } else {
        head = "HTTP/1.1 " + std::to_string(entry.status) + " OK\r\nContent-Type: " +
               entry.content_type + "\r\nContent-Length: " + std::to_string(entry.body.size()) +
               "\r\n";
        if (entry.gzip) head += "Content-Encoding: gzip\r\n";
        head += "Connection: close\r\n\r\n";
        if (method != "HEAD") head.append(reinterpret_cast<const char*>(entry.body.data()), entry.body.size());
    }
    size_t sent = 0;
    while (sent < head.size()) {
        const ssize_t n = ::send(fd, head.data() + sent, head.size() - sent, MSG_NOSIGNAL);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }
}

}  // namespace toy::net
