#include "toy/net/tls_socket.hpp"

#include <sstream>

namespace toy::net {

namespace {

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
    if (verify_result != 0) {
        os << " verify_err=\"" << tls_verify_error_name(verify_result) << "\" ("
           << verify_result << ")";
    }
    os << " " << handshake_ms << "ms";
    if (unclean_eof) os << " unclean-eof";
    if (!error.empty()) os << " error=\"" << error << "\"";
    return os.str();
}

#if !defined(__ANDROID__)
void set_android_tls_vm(void*) {}
void set_android_tls_bridge_class(std::string_view) {}
#endif

}  // namespace toy::net
