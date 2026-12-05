// Android TLS 1.2+ transport backed by the OS Conscrypt javax.net.ssl.SSLSocket via JNI.
//
// Why not OpenSSL on Android: Android's system libssl.so is BoringSSL (private, unstable ABI,
// no public headers) and libssl.so.3 does not exist on Android. Delegating TLS to the OS
// SSLSocket keeps zero vendored crypto code while enforcing the SAME invariants as desktop:
//   * system trust store (+ optional extra PEM CA bundle, never disabling verification);
//   * HTTPS endpoint identification (SAN dNSName / iPAddress, RFC 6125/2818) ALWAYS on;
//   * TLS 1.2 minimum; SNI sent for DNS names, omitted for IP literals (Conscrypt default).
#if defined(__ANDROID__)

#include "toy/net/tls_socket.hpp"

#include <arpa/inet.h>
#include <jni.h>
#include <pthread.h>
#include <unistd.h>

#include <algorithm>
#include <climits>
#include <mutex>
#include <utility>

#include "socket_util.hpp"

namespace toy::net {

namespace {

using Clock = detail::NetClock;

JavaVM* g_vm = nullptr;
std::string g_bridge_class = "com/example/cn/ToyTlsSocket";
std::mutex g_class_mu;
jclass g_tls_cls = nullptr;  // global ref
jmethodID g_m_ctor = nullptr;
jmethodID g_m_connect = nullptr;
jmethodID g_m_write = nullptr;
jmethodID g_m_read = nullptr;
jmethodID g_m_close = nullptr;
jmethodID g_m_provider = nullptr;

pthread_key_t g_detach_key;
pthread_once_t g_detach_once = PTHREAD_ONCE_INIT;

void detach_current_thread(void*) {
    if (g_vm) g_vm->DetachCurrentThread();
}

void make_detach_key() { (void)pthread_key_create(&g_detach_key, detach_current_thread); }

JNIEnv* get_env(bool* attached = nullptr) {
    if (attached) *attached = false;
    if (!g_vm) return nullptr;
    JNIEnv* env = nullptr;
    if (g_vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_OK) return env;
    if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return nullptr;
    (void)pthread_once(&g_detach_once, make_detach_key);
    (void)pthread_setspecific(g_detach_key, reinterpret_cast<void*>(1));
    if (attached) *attached = true;
    return env;
}

std::string jstring_to_utf8(JNIEnv* env, jstring s) {
    if (!s) return {};
    const char* p = env->GetStringUTFChars(s, nullptr);
    if (!p) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        return {};
    }
    std::string out(p);
    env->ReleaseStringUTFChars(s, p);
    return out;
}

struct LocalFrame {
    JNIEnv* env;
    explicit LocalFrame(JNIEnv* e) : env(e) { if (env) env->PushLocalFrame(64); }
    ~LocalFrame() { if (env) env->PopLocalFrame(nullptr); }
};

std::string describe_and_clear_exception(JNIEnv* env, jthrowable t) {
    if (!t) return "unknown JNI exception";
    LocalFrame frame(env);
    jclass cls = env->GetObjectClass(t);
    jmethodID to_str = env->GetMethodID(cls, "toString", "()Ljava/lang/String;");
    std::string msg = "TLS bridge exception";
    if (to_str) {
        if (auto s = static_cast<jstring>(env->CallObjectMethod(t, to_str)); s) {
            msg = jstring_to_utf8(env, s);
        }
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    return msg;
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

int deadline_timeout_ms(Clock::time_point deadline) {
    const int rem = detail::remaining_ms(deadline);
    return std::max(1, rem);
}

bool bind_bridge(JNIEnv* env, std::string& err) {
    std::lock_guard<std::mutex> lk(g_class_mu);
    if (g_tls_cls) return true;
    LocalFrame frame(env);
    jclass local = env->FindClass(g_bridge_class.c_str());
    if (!local) {
        err = "Android TLS bridge class not found: " + g_bridge_class;
        if (env->ExceptionCheck()) env->ExceptionClear();
        return false;
    }
    g_tls_cls = static_cast<jclass>(env->NewGlobalRef(local));
    g_m_ctor = env->GetMethodID(g_tls_cls, "<init>", "()V");
    g_m_connect = env->GetMethodID(
        g_tls_cls, "connect",
        "(Ljava/lang/String;IIILjava/lang/String;)[Ljava/lang/String;");
    g_m_write = env->GetMethodID(g_tls_cls, "write", "([BIII)V");
    g_m_read = env->GetMethodID(g_tls_cls, "read", "([BIII)I");
    g_m_close = env->GetMethodID(g_tls_cls, "close", "()V");
    g_m_provider = env->GetStaticMethodID(g_tls_cls, "providerDescription", "()Ljava/lang/String;");
    if (env->ExceptionCheck() || !g_m_ctor || !g_m_connect || !g_m_write || !g_m_read ||
        !g_m_close || !g_m_provider) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        err = "Android TLS bridge method lookup failed on " + g_bridge_class;
        return false;
    }
    return true;
}

}  // namespace

void set_android_tls_vm(void* java_vm) {
    std::lock_guard<std::mutex> lk(g_class_mu);
    if (g_vm == java_vm) return;
    if (g_tls_cls) {
        if (JNIEnv* env = get_env()) env->DeleteGlobalRef(g_tls_cls);
        g_tls_cls = nullptr;
    }
    g_vm = static_cast<JavaVM*>(java_vm);
}

void set_android_tls_bridge_class(std::string_view jni_class_name) {
    std::lock_guard<std::mutex> lk(g_class_mu);
    if (jni_class_name.empty()) return;
    g_bridge_class = std::string(jni_class_name);
    if (g_tls_cls) {
        if (JNIEnv* env = get_env()) env->DeleteGlobalRef(g_tls_cls);
        g_tls_cls = nullptr;
    }
}

const char* tls_verify_error_name(long verify_result) {
    return verify_result == 0 ? "ok" : "certificate or hostname verification failed";
}

struct TlsSocket::Impl {
    jobject sock = nullptr;  // global ref to ToyTlsSocket
    jbyteArray io_buf = nullptr;  // global ref to 16 KiB reusable byte[]
    bool handshake_done = false;
    bool fatal_error = false;
    bool eof = false;
    TlsHandshakeInfo info;

    ~Impl() { close(); }

    void close() noexcept {
        JNIEnv* env = get_env();
        if (env) {
            LocalFrame frame(env);
            if (sock && g_m_close) {
                env->CallVoidMethod(sock, g_m_close);
                if (env->ExceptionCheck()) env->ExceptionClear();
            }
            if (sock) env->DeleteGlobalRef(sock);
            if (io_buf) env->DeleteGlobalRef(io_buf);
        }
        sock = nullptr;
        io_buf = nullptr;
        handshake_done = false;
        fatal_error = false;
        eof = false;
    }
};

TlsSocket::TlsSocket() : impl_(std::make_unique<Impl>()) {}
TlsSocket::~TlsSocket() = default;

bool TlsSocket::valid() const {
    return impl_ && impl_->handshake_done && impl_->sock && !impl_->fatal_error;
}

const TlsHandshakeInfo& TlsSocket::info() const { return impl_->info; }

std::string runtime_openssl_version() {
    JNIEnv* env = get_env();
    if (!env) return "Android Conscrypt (no JVM)";
    LocalFrame frame(env);
    std::string err;
    if (!bind_bridge(env, err)) return "Android Conscrypt (" + err + ")";
    auto s = static_cast<jstring>(env->CallStaticObjectMethod(g_tls_cls, g_m_provider));
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return "Android Conscrypt";
    }
    const std::string v = jstring_to_utf8(env, s);
    return v.empty() ? "Android Conscrypt" : v;
}

bool TlsSocket::handshake(int fd, std::string_view, const TlsConfig&,
                          Clock::time_point, std::string& err) {
    if (fd >= 0) ::close(fd);  // unconditional ownership per API contract
    impl_->close();
    impl_->info = TlsHandshakeInfo{};
    impl_->info.attempted = true;
    impl_->fatal_error = true;
    err = "Android TLS requires connect_and_handshake(host, port, ...) (Conscrypt owns its socket)";
    impl_->info.error = err;
    return false;
}

bool TlsSocket::connect_and_handshake(std::string_view host, uint16_t port,
                                      uint32_t connect_timeout_ms, const TlsConfig& config,
                                      Clock::time_point deadline, std::string& err) {
    impl_->close();
    impl_->info = TlsHandshakeInfo{};
    impl_->info.attempted = true;
    const auto t0 = Clock::now();

    auto fail = [&](std::string msg) {
        impl_->info.handshake_ms =
            std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        impl_->info.error = msg;
        impl_->info.verify_result = -1;
        impl_->fatal_error = true;
        err = std::move(msg);
        return false;
    };

    std::string h = unbracket_host(host);
    if (h.size() > 1 && h.back() == '.') h.pop_back();
    if (h.empty() || h.find('\0') != std::string::npos) return fail("TLS setup failed: invalid host");
    impl_->info.host = h;
    if (!is_ip_literal(h)) impl_->info.sni_host = h;

    JNIEnv* env = get_env();
    if (!env) return fail("Android TLS failed: JVM not registered (call set_android_tls_vm)");
    LocalFrame frame(env);
    if (!bind_bridge(env, err)) return fail(err);

    jobject local_sock = env->NewObject(g_tls_cls, g_m_ctor);
    if (env->ExceptionCheck()) {
        jthrowable t = env->ExceptionOccurred();
        env->ExceptionClear();
        return fail(describe_and_clear_exception(env, t));
    }
    if (!local_sock) return fail("Android TLS failed: could not allocate ToyTlsSocket");

    const int remaining = detail::remaining_ms(deadline);
    if (remaining == 0) return fail("TLS setup timed out before connect");
    const int ct_ms = static_cast<int>(std::min<uint32_t>(
        std::max(1u, connect_timeout_ms), static_cast<uint32_t>(remaining)));
    const int rw_ms = deadline_timeout_ms(deadline);

    jstring jhost = env->NewStringUTF(h.c_str());
    const std::string ca = config.extra_ca_file.empty() ? std::string() : config.extra_ca_file.string();
    jstring jca = env->NewStringUTF(ca.c_str());
    auto meta = static_cast<jobjectArray>(env->CallObjectMethod(
        local_sock, g_m_connect, jhost, static_cast<jint>(port), static_cast<jint>(ct_ms),
        static_cast<jint>(rw_ms), jca));
    if (env->ExceptionCheck()) {
        jthrowable t = env->ExceptionOccurred();
        env->ExceptionClear();
        env->CallVoidMethod(local_sock, g_m_close);
        if (env->ExceptionCheck()) env->ExceptionClear();
        return fail("TLS handshake failed for " + h + ": " + describe_and_clear_exception(env, t));
    }

    // meta = {protocol, cipher, subjectCn, issuerCn, subjectOneline, dnsSansCsv, ipSansCsv}
    auto get_elem = [&](jsize idx) {
        auto s = static_cast<jstring>(env->GetObjectArrayElement(meta, idx));
        return jstring_to_utf8(env, s);
    };
    if (meta && env->GetArrayLength(meta) >= 7) {
        impl_->info.protocol_version = get_elem(0);
        impl_->info.cipher_suite = get_elem(1);
        impl_->info.peer_subject_cn = get_elem(2);
        impl_->info.peer_issuer_cn = get_elem(3);
        impl_->info.peer_subject = get_elem(4);
        auto split_csv = [&](const std::string& csv, std::vector<std::string>& out) {
            size_t pos = 0;
            while (pos <= csv.size() && out.size() < 64) {
                const size_t comma = csv.find(',', pos);
                const size_t end = comma == std::string::npos ? csv.size() : comma;
                if (end > pos) out.push_back(csv.substr(pos, end - pos));
                if (comma == std::string::npos) break;
                pos = comma + 1;
            }
        };
        split_csv(get_elem(5), impl_->info.peer_dns_names);
        split_csv(get_elem(6), impl_->info.peer_ip_addresses);
    }

    jbyteArray local_buf = env->NewByteArray(16384);
    if (!local_buf || env->ExceptionCheck()) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->CallVoidMethod(local_sock, g_m_close);
        if (env->ExceptionCheck()) env->ExceptionClear();
        return fail("Android TLS failed: could not allocate I/O buffer");
    }
    impl_->sock = env->NewGlobalRef(local_sock);
    impl_->io_buf = static_cast<jbyteArray>(env->NewGlobalRef(local_buf));
    impl_->handshake_done = true;
    impl_->info.verified = true;
    impl_->info.verify_result = 0;
    impl_->info.handshake_ms =
        std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    return true;
}

bool TlsSocket::send_all(std::string_view data, Clock::time_point deadline, std::string& err) {
    if (!valid()) {
        err = "TLS write on unestablished connection";
        return false;
    }
    JNIEnv* env = get_env();
    if (!env) {
        err = "TLS write failed: no JNIEnv";
        return false;
    }
    LocalFrame frame(env);
    size_t sent = 0;
    while (sent < data.size()) {
        if (detail::remaining_ms(deadline) == 0) {
            err = "TLS send timed out";
            return false;
        }
        const jint chunk = static_cast<jint>(
            std::min<size_t>(data.size() - sent, static_cast<size_t>(env->GetArrayLength(impl_->io_buf))));
        env->SetByteArrayRegion(impl_->io_buf, 0, chunk,
                                reinterpret_cast<const jbyte*>(data.data() + sent));
        env->CallVoidMethod(impl_->sock, g_m_write, impl_->io_buf, 0, chunk,
                            static_cast<jint>(deadline_timeout_ms(deadline)));
        if (env->ExceptionCheck()) {
            jthrowable t = env->ExceptionOccurred();
            env->ExceptionClear();
            impl_->fatal_error = true;
            err = "TLS write failed: " + describe_and_clear_exception(env, t);
            return false;
        }
        sent += static_cast<size_t>(chunk);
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
    JNIEnv* env = get_env();
    if (!env) {
        err = "TLS read failed: no JNIEnv";
        return -1;
    }
    LocalFrame frame(env);
    const jint cap = static_cast<jint>(std::min<size_t>(
        16384, std::min<size_t>(hard_cap - out.size(), static_cast<size_t>(env->GetArrayLength(impl_->io_buf)))));
    jint n = env->CallIntMethod(impl_->sock, g_m_read, impl_->io_buf, 0, cap,
                                static_cast<jint>(deadline_timeout_ms(deadline)));
    if (env->ExceptionCheck()) {
        jthrowable t = env->ExceptionOccurred();
        env->ExceptionClear();
        LocalFrame ef(env);
        jclass timeout_cls = env->FindClass("java/net/SocketTimeoutException");
        if (timeout_cls && env->IsInstanceOf(t, timeout_cls)) {
            err = "read timed out";
            return -1;
        }
        // Conscrypt throws SSLException/SocketException when the peer closes TCP without
        // close_notify. Mirror desktop: record unclean_eof and return transport EOF (0);
        // loader.cpp still enforces Content-Length / chunked framing on the byte stream.
        impl_->info.unclean_eof = true;
        impl_->eof = true;
        return 0;
    }
    if (n < 0) {
        impl_->eof = true;
        return 0;
    }
    if (n == 0) return 1;
    const size_t old_size = out.size();
    out.resize(old_size + static_cast<size_t>(n));
    env->GetByteArrayRegion(impl_->io_buf, 0, n, reinterpret_cast<jbyte*>(out.data() + old_size));
    return 1;
}

void TlsSocket::close() noexcept {
    if (impl_) impl_->close();
}

}  // namespace toy::net

#else

namespace toy::net {}  // non-empty TU under -Wpedantic

#endif  // defined(__ANDROID__)
