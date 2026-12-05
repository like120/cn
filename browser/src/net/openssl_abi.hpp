// Internal OpenSSL C API surface (Phase 10.1).
//
// OpenSSL is used strictly as an OS-provided shared library (libssl / libcrypto),
// like libc or pthread — no third-party source code is vendored into this tree.
// When libssl-dev headers are installed we include <openssl/*.h> directly. On
// runtime-only systems that ship libssl.so.3 / libcrypto.so.3 without headers,
// we declare the minimal, stable OpenSSL 3.0 C ABI subset used by TlsSocket and
// the loopback TLS test server. Every constant and struct layout below was
// verified against OpenSSL 3.0 public headers (ssl.h, tls1.h, x509v3.h, err.h).
#pragma once

#if defined(__has_include)
#  if __has_include(<openssl/ssl.h>) && __has_include(<openssl/err.h>) && \
      __has_include(<openssl/x509v3.h>)
#    define TOY_HAVE_OPENSSL_HEADERS 1
#  endif
#endif

#ifdef TOY_HAVE_OPENSSL_HEADERS

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#else

#include <cstddef>
#include <cstdint>

extern "C" {

struct ssl_ctx_st;
struct ssl_st;
struct ssl_method_st;
struct ssl_cipher_st;
struct x509_st;
struct X509_name_st;
struct X509_VERIFY_PARAM_st;
struct x509_store_ctx_st;
struct asn1_string_st;
struct stack_st;
struct ossl_init_settings_st;

typedef struct ssl_ctx_st SSL_CTX;
typedef struct ssl_st SSL;
typedef struct ssl_method_st SSL_METHOD;
typedef struct ssl_cipher_st SSL_CIPHER;
typedef struct x509_st X509;
typedef struct X509_name_st X509_NAME;
typedef struct X509_VERIFY_PARAM_st X509_VERIFY_PARAM;
typedef struct x509_store_ctx_st X509_STORE_CTX;
typedef struct asn1_string_st ASN1_STRING;
typedef struct asn1_string_st ASN1_IA5STRING;
typedef struct asn1_string_st ASN1_OCTET_STRING;
typedef struct stack_st OPENSSL_STACK;
typedef int (*SSL_verify_cb)(int preverify_ok, X509_STORE_CTX* x509_ctx);

// Public non-opaque struct from OpenSSL x509v3.h (ABI-stable since OpenSSL 1.0):
// an int tag followed by a union of pointers (one pointer wide on all targets).
typedef struct GENERAL_NAME_st {
    int type;
    union {
        char* ptr;
        ASN1_IA5STRING* dNSName;
        ASN1_OCTET_STRING* iPAddress;
    } d;
} GENERAL_NAME;

int OPENSSL_init_ssl(uint64_t opts, const ossl_init_settings_st* settings);
const char* OpenSSL_version(int type);

const SSL_METHOD* TLS_client_method(void);
const SSL_METHOD* TLS_server_method(void);
SSL_CTX* SSL_CTX_new(const SSL_METHOD* meth);
void SSL_CTX_free(SSL_CTX* ctx);
int SSL_CTX_set_default_verify_paths(SSL_CTX* ctx);
int SSL_CTX_load_verify_locations(SSL_CTX* ctx, const char* CAfile, const char* CApath);
void SSL_CTX_set_verify(SSL_CTX* ctx, int mode, SSL_verify_cb callback);
void SSL_CTX_set_cert_verify_callback(SSL_CTX* ctx, int (*cb)(X509_STORE_CTX*, void*), void* arg);
uint64_t SSL_CTX_set_options(SSL_CTX* ctx, uint64_t op);
long SSL_CTX_ctrl(SSL_CTX* ctx, int cmd, long larg, void* parg);
long SSL_CTX_callback_ctrl(SSL_CTX* ctx, int cmd, void (*fp)(void));
int SSL_CTX_use_certificate_chain_file(SSL_CTX* ctx, const char* file);
int SSL_CTX_use_PrivateKey_file(SSL_CTX* ctx, const char* file, int type);
int SSL_CTX_check_private_key(const SSL_CTX* ctx);

SSL* SSL_new(SSL_CTX* ctx);
void SSL_free(SSL* ssl);
int SSL_set_fd(SSL* s, int fd);
long SSL_ctrl(SSL* ssl, int cmd, long larg, void* parg);
int SSL_set1_host(SSL* s, const char* hostname);
X509_VERIFY_PARAM* SSL_get0_param(SSL* ssl);
int X509_VERIFY_PARAM_set1_ip_asc(X509_VERIFY_PARAM* param, const char* ipasc);
void X509_VERIFY_PARAM_set_hostflags(X509_VERIFY_PARAM* param, unsigned int flags);
int SSL_connect(SSL* ssl);
int SSL_accept(SSL* ssl);
int SSL_read(SSL* ssl, void* buf, int num);
int SSL_write(SSL* ssl, const void* buf, int num);
int SSL_shutdown(SSL* ssl);
int SSL_get_error(const SSL* s, int ret_code);
long SSL_get_verify_result(const SSL* ssl);
int SSL_pending(const SSL* s);
const char* SSL_get_version(const SSL* s);
const SSL_CIPHER* SSL_get_current_cipher(const SSL* s);
const char* SSL_CIPHER_get_name(const SSL_CIPHER* c);
X509* SSL_get1_peer_certificate(const SSL* s);
const char* SSL_get_servername(const SSL* s, int type);
SSL_CTX* SSL_set_SSL_CTX(SSL* ssl, SSL_CTX* ctx);

void X509_free(X509* a);
X509_NAME* X509_get_subject_name(const X509* x);
X509_NAME* X509_get_issuer_name(const X509* x);
char* X509_NAME_oneline(const X509_NAME* a, char* buf, int size);
int X509_NAME_get_text_by_NID(const X509_NAME* name, int nid, char* buf, int len);
const char* X509_verify_cert_error_string(long n);
int X509_verify_cert(X509_STORE_CTX* ctx);
X509* X509_STORE_CTX_get0_cert(const X509_STORE_CTX* ctx);
int X509_STORE_CTX_get_error(const X509_STORE_CTX* ctx);
void* X509_get_ext_d2i(const X509* x, int nid, int* crit, int* idx);
void GENERAL_NAME_free(GENERAL_NAME* a);
int OPENSSL_sk_num(const OPENSSL_STACK* st);
void* OPENSSL_sk_value(const OPENSSL_STACK* st, int i);
void OPENSSL_sk_pop_free(OPENSSL_STACK* st, void (*func)(void*));
const unsigned char* ASN1_STRING_get0_data(const ASN1_STRING* x);
int ASN1_STRING_length(const ASN1_STRING* x);

unsigned long ERR_get_error(void);
unsigned long ERR_peek_error(void);
void ERR_error_string_n(unsigned long e, char* buf, size_t len);
void ERR_clear_error(void);

}  // extern "C"

// Constants from OpenSSL 3.0 public headers.
inline constexpr uint64_t OPENSSL_INIT_LOAD_CRYPTO_STRINGS = 0x00000002ULL;
inline constexpr uint64_t OPENSSL_INIT_LOAD_SSL_STRINGS = 0x00200000ULL;
inline constexpr int OPENSSL_VERSION = 0;

inline constexpr uint64_t SSL_OP_IGNORE_UNEXPECTED_EOF = (uint64_t{1} << 7);
inline constexpr uint64_t SSL_OP_NO_COMPRESSION = (uint64_t{1} << 17);
inline constexpr uint64_t SSL_OP_NO_RENEGOTIATION = (uint64_t{1} << 30);

inline constexpr int SSL_VERIFY_NONE = 0x00;
inline constexpr int SSL_VERIFY_PEER = 0x01;
inline constexpr int SSL_VERIFY_FAIL_IF_NO_PEER_CERT = 0x02;
inline constexpr int SSL_FILETYPE_PEM = 1;

inline constexpr int TLS1_2_VERSION = 0x0303;
inline constexpr int TLS1_3_VERSION = 0x0304;

inline constexpr int SSL_ERROR_NONE = 0;
inline constexpr int SSL_ERROR_SSL = 1;
inline constexpr int SSL_ERROR_WANT_READ = 2;
inline constexpr int SSL_ERROR_WANT_WRITE = 3;
inline constexpr int SSL_ERROR_SYSCALL = 5;
inline constexpr int SSL_ERROR_ZERO_RETURN = 6;
inline constexpr int SSL_R_UNEXPECTED_EOF_WHILE_READING = 294;

inline constexpr int SSL_CTRL_SET_TLSEXT_SERVERNAME_CB = 53;
inline constexpr int SSL_CTRL_SET_TLSEXT_SERVERNAME_ARG = 54;
inline constexpr int SSL_CTRL_SET_TLSEXT_HOSTNAME = 55;
inline constexpr int SSL_CTRL_SET_MIN_PROTO_VERSION = 123;
inline constexpr int SSL_CTRL_SET_MAX_PROTO_VERSION = 124;
inline constexpr int TLSEXT_NAMETYPE_host_name = 0;
inline constexpr int SSL_TLSEXT_ERR_OK = 0;
inline constexpr int SSL_TLSEXT_ERR_ALERT_FATAL = 2;

inline constexpr int NID_commonName = 13;
inline constexpr int NID_subject_alt_name = 85;
inline constexpr unsigned int X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS = 0x4;
inline constexpr long X509_V_OK = 0;
inline constexpr int GEN_DNS = 2;
inline constexpr int GEN_IPADD = 7;

inline int ERR_GET_REASON(unsigned long errcode) {
    return static_cast<int>(errcode & 0x7FFFFFUL);  // ERR_REASON_MASK
}

#endif  // !TOY_HAVE_OPENSSL_HEADERS

namespace toy::net::detail {

#ifdef TOY_HAVE_OPENSSL_HEADERS
using GeneralNames = STACK_OF(GENERAL_NAME);
inline int general_names_count(const GeneralNames* p) {
    return p ? sk_GENERAL_NAME_num(p) : 0;
}
inline const GENERAL_NAME* general_names_at(const GeneralNames* p, int i) {
    return sk_GENERAL_NAME_value(p, i);
}
inline void general_names_free(GeneralNames* p) {
    if (p) GENERAL_NAMES_free(p);
}
#else
using GeneralNames = OPENSSL_STACK;
inline int general_names_count(const GeneralNames* p) {
    return p ? OPENSSL_sk_num(p) : 0;
}
inline const GENERAL_NAME* general_names_at(const GeneralNames* p, int i) {
    return static_cast<const GENERAL_NAME*>(OPENSSL_sk_value(p, i));
}
inline void general_name_free_erased(void* p) {
    GENERAL_NAME_free(static_cast<GENERAL_NAME*>(p));
}
inline void general_names_free(GeneralNames* p) {
    if (p) OPENSSL_sk_pop_free(p, &general_name_free_erased);
}
#endif

}  // namespace toy::net::detail
