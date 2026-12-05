// Phase 10.1 — TLS 1.2+ client transport over system OpenSSL (libssl/libcrypto).
//
// Security invariants (intentionally non-configurable):
//   * Certificate chain verification is ALWAYS enabled (SSL_VERIFY_PEER).
//   * Hostname / IP-literal verification is ALWAYS enabled (SSL_set1_host with
//     NO_PARTIAL_WILDCARDS for DNS names, X509_VERIFY_PARAM_set1_ip_asc for IPs).
//   * Minimum protocol version defaults to TLS 1.2; compression & renegotiation off.
//   * SNI is sent for DNS hostnames (without trailing dot) and omitted for IP
//     literals per RFC 6066 §3.
//   * There is NO "insecure / skip verification" switch anywhere in this API.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace toy::net {

struct TlsConfig {
    // Optional additional PEM CA bundle trusted IN ADDITION to the OS trust store
    // (for private PKI / hermetic loopback tests). Never disables verification.
    std::filesystem::path extra_ca_file;
    // IANA/OpenSSL wire version floor; defaults to TLS 1.2 (0x0303).
    int min_proto_version = 0x0303;
};

struct TlsHandshakeInfo {
    bool attempted = false;
    bool verified = false;        // true iff handshake completed with verified cert + host
    bool unclean_eof = false;     // peer closed TCP without close_notify after handshake
    long verify_result = 0;       // X509_V_OK (0) on success; X509_V_ERR_* otherwise
    double handshake_ms = 0.0;
    std::string host;             // normalized verification target (DNS name or IP literal)
    std::string sni_host;         // SNI HostName sent; empty for IP literals
    std::string protocol_version; // e.g. "TLSv1.3", "TLSv1.2"
    std::string cipher_suite;     // e.g. "TLS_AES_128_GCM_SHA256"
    std::string peer_subject_cn;  // leaf certificate subject CN
    std::string peer_issuer_cn;   // leaf certificate issuer CN
    std::string peer_subject;     // one-line subject (X509_NAME_oneline)
    std::vector<std::string> peer_dns_names;      // subjectAltName dNSName entries (capped)
    std::vector<std::string> peer_ip_addresses;   // subjectAltName iPAddress entries (text)
    std::string error;            // explicit handshake / verification failure reason

    bool ok() const { return verified && error.empty(); }
    // Single-line structured summary for CLI / load logs.
    std::string summary() const;
};

// Owns a connected non-blocking TCP socket fd plus its SSL_CTX / SSL state.
// Drives all TLS I/O with poll() against absolute steady_clock deadlines so
// handshakes, writes and reads are strictly time-bounded.
class TlsSocket {
public:
    TlsSocket();
    ~TlsSocket();
    TlsSocket(const TlsSocket&) = delete;
    TlsSocket& operator=(const TlsSocket&) = delete;
    TlsSocket(TlsSocket&&) = delete;
    TlsSocket& operator=(TlsSocket&&) = delete;

    // Takes ownership of `fd` UNCONDITIONALLY (even on failure: `fd` is closed by
    // this object). `fd` must be a connected non-blocking stream socket.
    // `host` may be a DNS name, IPv4 literal, or bracketed/unbracketed IPv6 literal.
    bool handshake(int fd, std::string_view host, const TlsConfig& config,
                   std::chrono::steady_clock::time_point deadline, std::string& err);
#if defined(__ANDROID__)
    // Android backend: connects TCP + performs TLS 1.2+ handshake via the OS Conscrypt
    // SSLSocket (which owns its java.net.Socket rather than a caller-supplied POSIX fd).
    bool connect_and_handshake(std::string_view host, uint16_t port, uint32_t connect_timeout_ms,
                               const TlsConfig& config,
                               std::chrono::steady_clock::time_point deadline, std::string& err);
#endif

    bool valid() const;
    const TlsHandshakeInfo& info() const;

    // Same contract as the plain-socket helpers in ResourceLoader:
    //   send_all: writes all of `data` before `deadline`, or returns false + `err`.
    //   recv_more: appends up to 16 KiB of plaintext to `out`; returns 1 on data /
    //   progress, 0 on EOF, -1 on timeout / TLS failure (with `err` set).
    bool send_all(std::string_view data, std::chrono::steady_clock::time_point deadline,
                  std::string& err);
    int recv_more(std::vector<uint8_t>& out, std::chrono::steady_clock::time_point deadline,
                  size_t hard_cap, std::string& err);

    void close() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Runtime OpenSSL version banner, e.g. "OpenSSL 3.0.20 7 Apr 2026".
std::string runtime_openssl_version();

// Registers the hosting JVM (from JNI_OnLoad) and the JNI TLS bridge class (slash-separated,
// default "com/example/cn/ToyTlsSocket"). No-op on non-Android platforms.
void set_android_tls_vm(void* java_vm);
void set_android_tls_bridge_class(std::string_view jni_class_name);

// Internal platform hook used by TlsHandshakeInfo::summary().
const char* tls_verify_error_name(long verify_result);

}  // namespace toy::net
