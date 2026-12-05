// Android JNI bridge between com.example.cn.ToyEngine / ToyTlsSocket and the C++20 Toy Browser
// engine (libtoybrowser.so).
//
// Threading contract (mirrors ToyEngine.java): all instance calls for a given handle arrive on
// MainActivity's serialized engine HandlerThread. The only process-wide shared state is the
// lazily-initialized FontManager (mutex-guarded) and the Android TLS JVM bridge registration
// performed once in JNI_OnLoad.
//
// Exception safety: no C++ exception is ever allowed to unwind across a JNI frame — uncaught C++
// exceptions escaping into ART abort the process. Every entry point catches and records errors.

#include <jni.h>

#include <android/bitmap.h>
#include <android/log.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "toy/browser/tab.hpp"
#include "toy/js/value.hpp"
#include "toy/js/vm.hpp"
#include "toy/net/tls_socket.hpp"
#include "toy/net/url.hpp"
#include "toy/paint/ttf.hpp"

namespace {

constexpr const char* kLogTag = "ToyBrowserJNI";
constexpr const char* kTlsBridgeClass = "com/example/cn/ToyTlsSocket";

void log_error(const char* what, const std::string& detail) {
    __android_log_print(ANDROID_LOG_ERROR, kLogTag, "%s: %s", what, detail.c_str());
}

struct EngineHandle {
    std::unique_ptr<toy::browser::Tab> tab;
    int width = 0;
    int height = 0;
    std::string last_error;
};

EngineHandle* from_handle(jlong handle) {
    return reinterpret_cast<EngineHandle*>(static_cast<uintptr_t>(handle));
}

// Converts UTF-16 (jchar) -> UTF-8 via the engine's lossless converter (handles surrogate pairs,
// so emoji / supplementary plane characters survive intact, unlike NewStringUTF modified UTF-8).
std::string from_jstring(JNIEnv* env, jstring s) {
    if (!s) return {};
    const jsize len = env->GetStringLength(s);
    if (len <= 0) return {};
    const jchar* chars = env->GetStringChars(s, nullptr);
    if (!chars) return {};
    std::u16string u16(reinterpret_cast<const char16_t*>(chars), static_cast<size_t>(len));
    env->ReleaseStringChars(s, chars);
    return toy::js::u16_to_utf8(u16);
}

// Converts UTF-8 -> jstring via UTF-16 (malformed bytes become U+FFFD inside utf8_to_u16).
jstring to_jstring(JNIEnv* env, std::string_view utf8) {
    const std::u16string u16 = toy::js::utf8_to_u16(utf8);
    return env->NewString(reinterpret_cast<const jchar*>(u16.data()),
                          static_cast<jsize>(u16.size()));
}

std::shared_ptr<toy::paint::FontManager> shared_fonts() {
    static std::mutex mu;
    static std::shared_ptr<toy::paint::FontManager> fonts;
    std::lock_guard<std::mutex> lock(mu);
    if (!fonts) fonts = std::make_shared<toy::paint::FontManager>();
    return fonts;
}

size_t cached_font_count() {
    return shared_fonts()->loaded_font_count();
}

double max_scroll_for(EngineHandle& h) {
    if (!h.tab) return 0.0;
    h.tab->ensure_layout();
    const toy::layout::LayoutTree* lt = h.tab->layout();
    if (!lt) return 0.0;
    return std::max(0.0, lt->document_height() - static_cast<double>(h.height));
}

std::string resolve_link_at(toy::browser::Tab& tab, double x, double y) {
    tab.ensure_layout();
    const toy::layout::LayoutTree* lt = tab.layout();
    toy::dom::Document* doc = tab.document();
    if (!lt || !doc) return {};

    toy::layout::LayoutBoxId bid = lt->hit_test(x, y + tab.scroll_y());
    if (!bid) return {};
    toy::dom::NodeId node = toy::dom::kNullNode;
    for (toy::layout::LayoutBoxId cur = bid; cur; cur = lt->boxes()[cur].parent) {
        if (lt->boxes()[cur].dom_node) {
            node = lt->boxes()[cur].dom_node;
            break;
        }
    }
    if (!node || !doc->is_valid(node)) return {};
    while (node && !doc->node(node).is_element()) node = doc->parent(node);

    std::optional<toy::net::Url> base = toy::net::parse_url(tab.url());
    for (toy::dom::NodeId cur = node; cur && doc->is_valid(cur); cur = doc->parent(cur)) {
        if (!doc->node(cur).is_element()) continue;
        const std::string_view tag = doc->tag_name(cur);
        if (tag != "a" && tag != "area") continue;
        auto href = doc->get_attribute(cur, "href");
        if (!href || href->empty()) continue;
        auto resolved = toy::net::parse_url(*href, base ? &*base : nullptr);
        return resolved ? resolved->serialize() : std::string(*href);
    }
    return {};
}

std::string format_stats(const toy::browser::Tab::Stats& s) {
    std::ostringstream os;
    os << "CSS " << s.style_builds << " · 布局 " << s.layout_builds << " · DL "
       << s.display_list_builds << " · 光栅 " << s.rasterizations << " (缓存 " << s.cached_frame_hits
       << " / 增量 " << s.dirty_rect_rasters << ") · JS " << s.scripts_executed;
    return os.str();
}

std::string value_to_display(toy::browser::Tab& tab, toy::js::Value v) {
    if (v.is_undefined()) return "undefined";
    if (v.is_null()) return "null";
    if (v.is_bool()) return v.as_bool() ? "true" : "false";
    if (v.is_number()) return toy::js::number_to_string(v.as_number());
    if (v.is_string()) return v.as_string() ? v.as_string()->utf8 : std::string();
    if (toy::js::Vm* vm = tab.vm()) {
        toy::js::Completion out;
        std::string s = vm->to_utf8(v, out);
        if (!out.is_abrupt()) return s;
    }
    return "[object Object]";
}

template <typename Fn>
auto guarded(EngineHandle* h, const char* op, Fn&& fn, decltype(fn()) fallback) -> decltype(fn()) {
    try {
        return fn();
    } catch (const std::exception& e) {
        if (h) h->last_error = std::string(op) + ": " + e.what();
        log_error(op, e.what());
    } catch (...) {
        if (h) h->last_error = std::string(op) + ": unknown native exception";
        log_error(op, "unknown native exception");
    }
    return fallback;
}

}  // namespace

extern "C" {

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* /*reserved*/) {
    toy::net::set_android_tls_vm(static_cast<void*>(vm));
    toy::net::set_android_tls_bridge_class(kTlsBridgeClass);
    return JNI_VERSION_1_6;
}

JNIEXPORT jlong JNICALL Java_com_example_cn_ToyEngine_nativeCreate(
    JNIEnv* env, jclass /*cls*/, jint viewportWidth, jint viewportHeight, jstring userAgent,
    jstring acceptLanguage, jboolean enableJs) {
    try {
        auto h = std::make_unique<EngineHandle>();
        h->width = std::clamp<int>(viewportWidth, 1, 8192);
        h->height = std::clamp<int>(viewportHeight, 1, 16384);

        toy::browser::TabOptions opts;
        opts.viewport_width = h->width;
        opts.viewport_height = h->height;
        opts.execute_scripts = (enableJs == JNI_TRUE);
        opts.shared_fonts = shared_fonts();
        opts.load_options.user_agent = from_jstring(env, userAgent);
        opts.load_options.accept_language = from_jstring(env, acceptLanguage);
        // Public-web browsing on a phone routinely sees slower RTTs than desktop loopback.
        opts.load_options.connect_timeout_ms = 10000;
        opts.load_options.total_timeout_ms = 25000;
        opts.load_options.max_redirects = 10;
        opts.load_options.file_sandbox_root = "/data/local/tmp";

        h->tab = std::make_unique<toy::browser::Tab>(std::move(opts));
        return static_cast<jlong>(reinterpret_cast<uintptr_t>(h.release()));
    } catch (const std::exception& e) {
        log_error("nativeCreate", e.what());
        return 0;
    } catch (...) {
        log_error("nativeCreate", "unknown native exception");
        return 0;
    }
}

JNIEXPORT void JNICALL Java_com_example_cn_ToyEngine_nativeDestroy(
    JNIEnv* /*env*/, jclass /*cls*/, jlong handle) {
    delete from_handle(handle);
}

JNIEXPORT jboolean JNICALL Java_com_example_cn_ToyEngine_nativeNavigate(
    JNIEnv* env, jclass /*cls*/, jlong handle, jstring url) {
    EngineHandle* h = from_handle(handle);
    if (!h || !h->tab) return JNI_FALSE;
    const std::string u = from_jstring(env, url);
    return guarded(
        h, "nativeNavigate",
        [&]() -> jboolean {
            h->last_error.clear();
            const bool ok = h->tab->navigate(u);
            if (!ok && !h->tab->page_errors().empty()) h->last_error = h->tab->page_errors().back();
            return ok ? JNI_TRUE : JNI_FALSE;
        },
        JNI_FALSE);
}

JNIEXPORT jboolean JNICALL Java_com_example_cn_ToyEngine_nativeLoadHtml(
    JNIEnv* env, jclass /*cls*/, jlong handle, jstring html, jstring baseUrl) {
    EngineHandle* h = from_handle(handle);
    if (!h || !h->tab) return JNI_FALSE;
    const std::string body = from_jstring(env, html);
    const std::string base = from_jstring(env, baseUrl);
    return guarded(
        h, "nativeLoadHtml",
        [&]() -> jboolean {
            h->last_error.clear();
            return h->tab->load_html(body, base) ? JNI_TRUE : JNI_FALSE;
        },
        JNI_FALSE);
}

JNIEXPORT void JNICALL Java_com_example_cn_ToyEngine_nativeResize(
    JNIEnv* /*env*/, jclass /*cls*/, jlong handle, jint width, jint height) {
    EngineHandle* h = from_handle(handle);
    if (!h || !h->tab) return;
    guarded(
        h, "nativeResize",
        [&]() -> jint {
            h->width = std::clamp<int>(width, 1, 8192);
            h->height = std::clamp<int>(height, 1, 16384);
            h->tab->resize_viewport(h->width, h->height);
            return 0;
        },
        0);
}

JNIEXPORT jint JNICALL Java_com_example_cn_ToyEngine_nativeRender(
    JNIEnv* env, jclass /*cls*/, jlong handle, jobject target) {
    EngineHandle* h = from_handle(handle);
    if (!h || !h->tab || !target) return -1;
    return guarded(
        h, "nativeRender",
        [&]() -> jint {
            AndroidBitmapInfo info{};
            if (AndroidBitmap_getInfo(env, target, &info) != ANDROID_BITMAP_RESULT_SUCCESS) {
                return -1;
            }
            if (info.format != ANDROID_BITMAP_FORMAT_RGBA_8888) return -1;

            const toy::paint::Bitmap& frame = h->tab->render_ref(false);
            if (info.width != static_cast<uint32_t>(frame.width()) ||
                info.height != static_cast<uint32_t>(frame.height())) {
                return 1;  // caller reallocates Bitmap to nativeGetFrameWidth/Height and retries
            }

            void* pixels = nullptr;
            if (AndroidBitmap_lockPixels(env, target, &pixels) != ANDROID_BITMAP_RESULT_SUCCESS ||
                !pixels) {
                return -1;
            }
            const auto* src = reinterpret_cast<const uint8_t*>(frame.premul_pixels().data());
            const size_t src_stride = static_cast<size_t>(frame.width()) * 4u;
            // Android ARGB_8888 stores premultiplied 0xAARRGGBB uint32 words (little-endian BGRA
            // bytes), whereas the engine stores premultiplied R,G,B,A bytes. Assemble uint32
            // words explicitly so R/B swap is correct on any endianness without unpremultiplying.
            for (uint32_t y = 0; y < info.height; ++y) {
                auto* dst = reinterpret_cast<uint32_t*>(
                    static_cast<uint8_t*>(pixels) + static_cast<size_t>(y) * info.stride);
                const uint8_t* s = src + static_cast<size_t>(y) * src_stride;
                for (uint32_t x = 0; x < info.width; ++x, s += 4) {
                    const uint32_t r = s[0];
                    const uint32_t g = s[1];
                    const uint32_t b = s[2];
                    const uint32_t a = s[3];
                    dst[x] = (a << 24u) | (r << 16u) | (g << 8u) | b;
                }
            }
            AndroidBitmap_unlockPixels(env, target);
            return 0;
        },
        static_cast<jint>(-1));
}

JNIEXPORT jint JNICALL Java_com_example_cn_ToyEngine_nativeGetFrameWidth(
    JNIEnv* /*env*/, jclass /*cls*/, jlong handle) {
    EngineHandle* h = from_handle(handle);
    if (!h || !h->tab) return 0;
    return guarded(
        h, "nativeGetFrameWidth", [&]() -> jint { return h->tab->render_ref(false).width(); }, 0);
}

JNIEXPORT jint JNICALL Java_com_example_cn_ToyEngine_nativeGetFrameHeight(
    JNIEnv* /*env*/, jclass /*cls*/, jlong handle) {
    EngineHandle* h = from_handle(handle);
    if (!h || !h->tab) return 0;
    return guarded(
        h, "nativeGetFrameHeight", [&]() -> jint { return h->tab->render_ref(false).height(); }, 0);
}

JNIEXPORT jdouble JNICALL Java_com_example_cn_ToyEngine_nativeScrollTo(
    JNIEnv* /*env*/, jclass /*cls*/, jlong handle, jdouble y) {
    EngineHandle* h = from_handle(handle);
    if (!h || !h->tab) return 0.0;
    return guarded(
        h, "nativeScrollTo",
        [&]() -> jdouble {
            const double target = std::isfinite(y) ? y : 0.0;
            h->tab->scroll_to(target);
            return h->tab->scroll_y();
        },
        0.0);
}

JNIEXPORT jboolean JNICALL Java_com_example_cn_ToyEngine_nativeClick(
    JNIEnv* /*env*/, jclass /*cls*/, jlong handle, jdouble x, jdouble y) {
    EngineHandle* h = from_handle(handle);
    if (!h || !h->tab) return JNI_FALSE;
    return guarded(
        h, "nativeClick",
        [&]() -> jboolean { return h->tab->click(x, y) ? JNI_TRUE : JNI_FALSE; },
        JNI_FALSE);
}

JNIEXPORT jstring JNICALL Java_com_example_cn_ToyEngine_nativeLinkAt(
    JNIEnv* env, jclass /*cls*/, jlong handle, jdouble x, jdouble y) {
    EngineHandle* h = from_handle(handle);
    if (!h || !h->tab) return nullptr;
    const std::string link =
        guarded(h, "nativeLinkAt", [&]() -> std::string { return resolve_link_at(*h->tab, x, y); },
                std::string{});
    return link.empty() ? nullptr : to_jstring(env, link);
}

JNIEXPORT jboolean JNICALL Java_com_example_cn_ToyEngine_nativeBack(
    JNIEnv* /*env*/, jclass /*cls*/, jlong handle) {
    EngineHandle* h = from_handle(handle);
    if (!h || !h->tab) return JNI_FALSE;
    return guarded(
        h, "nativeBack", [&]() -> jboolean { return h->tab->back() ? JNI_TRUE : JNI_FALSE; },
        JNI_FALSE);
}

JNIEXPORT jboolean JNICALL Java_com_example_cn_ToyEngine_nativeForward(
    JNIEnv* /*env*/, jclass /*cls*/, jlong handle) {
    EngineHandle* h = from_handle(handle);
    if (!h || !h->tab) return JNI_FALSE;
    return guarded(
        h, "nativeForward", [&]() -> jboolean { return h->tab->forward() ? JNI_TRUE : JNI_FALSE; },
        JNI_FALSE);
}

JNIEXPORT jboolean JNICALL Java_com_example_cn_ToyEngine_nativeReload(
    JNIEnv* /*env*/, jclass /*cls*/, jlong handle) {
    EngineHandle* h = from_handle(handle);
    if (!h || !h->tab) return JNI_FALSE;
    return guarded(
        h, "nativeReload", [&]() -> jboolean { return h->tab->reload() ? JNI_TRUE : JNI_FALSE; },
        JNI_FALSE);
}

JNIEXPORT jobjectArray JNICALL Java_com_example_cn_ToyEngine_nativeGetState(
    JNIEnv* env, jclass /*cls*/, jlong handle) {
    EngineHandle* h = from_handle(handle);
    jclass str_cls = env->FindClass("java/lang/String");
    if (!str_cls) return nullptr;
    jobjectArray arr = env->NewObjectArray(7, str_cls, nullptr);
    env->DeleteLocalRef(str_cls);
    if (!arr) return nullptr;
    if (!h || !h->tab) return arr;

    std::string url;
    std::string title;
    std::string back = "0";
    std::string fwd = "0";
    std::string scroll_y = "0";
    std::string max_scroll = "0";
    std::string stats;
    guarded(
        h, "nativeGetState",
        [&]() -> jint {
            url = h->tab->url();
            title = h->tab->title();
            back = h->tab->can_go_back() ? "1" : "0";
            fwd = h->tab->can_go_forward() ? "1" : "0";
            const double msy = max_scroll_for(*h);
            std::ostringstream sy;
            sy << h->tab->scroll_y();
            scroll_y = sy.str();
            std::ostringstream my;
            my << msy;
            max_scroll = my.str();
            stats = format_stats(h->tab->stats());
            return 0;
        },
        0);

    const std::string fields[7] = {url, title, back, fwd, scroll_y, max_scroll, stats};
    for (jsize i = 0; i < 7; ++i) {
        jstring s = to_jstring(env, fields[static_cast<size_t>(i)]);
        env->SetObjectArrayElement(arr, i, s);
        if (s) env->DeleteLocalRef(s);
    }
    return arr;
}

JNIEXPORT jstring JNICALL Java_com_example_cn_ToyEngine_nativeGetLogs(
    JNIEnv* env, jclass /*cls*/, jlong handle) {
    EngineHandle* h = from_handle(handle);
    if (!h || !h->tab) return to_jstring(env, "");
    const std::string text = guarded(
        h, "nativeGetLogs",
        [&]() -> std::string {
            std::string out;
            auto append_lines = [&out](std::string_view prefix,
                                       const std::vector<std::string>& lines) {
                for (const auto& line : lines) {
                    out.append(prefix);
                    out.append(line);
                    out.push_back('\n');
                }
            };
            append_lines("[net] ", h->tab->load_log());
            append_lines("[console] ", h->tab->console_log());
            append_lines("[error] ", h->tab->page_errors());
            if (!h->last_error.empty()) {
                out.append("[jni] ");
                out.append(h->last_error);
                out.push_back('\n');
            }
            return out;
        },
        std::string{});
    return to_jstring(env, text);
}

JNIEXPORT void JNICALL Java_com_example_cn_ToyEngine_nativeClearLogs(
    JNIEnv* /*env*/, jclass /*cls*/, jlong handle) {
    EngineHandle* h = from_handle(handle);
    if (!h || !h->tab) return;
    guarded(
        h, "nativeClearLogs",
        [&]() -> jint {
            h->tab->clear_logs();
            h->last_error.clear();
            return 0;
        },
        0);
}

JNIEXPORT jstring JNICALL Java_com_example_cn_ToyEngine_nativeSavePng(
    JNIEnv* env, jclass /*cls*/, jlong handle, jstring path, jboolean fullPage) {
    EngineHandle* h = from_handle(handle);
    const std::string p = from_jstring(env, path);
    if (!h || !h->tab) return to_jstring(env, "no active tab");
    if (p.empty()) return to_jstring(env, "empty output path");
    const std::string err = guarded(
        h, "nativeSavePng",
        [&]() -> std::string { return h->tab->save_png(p, fullPage == JNI_TRUE); },
        std::string("nativeSavePng threw an exception"));
    return to_jstring(env, err);
}

JNIEXPORT jstring JNICALL Java_com_example_cn_ToyEngine_nativeEval(
    JNIEnv* env, jclass /*cls*/, jlong handle, jstring source) {
    EngineHandle* h = from_handle(handle);
    const std::string src = from_jstring(env, source);
    if (!h || !h->tab) return to_jstring(env, "Error: no active tab");
    const std::string out = guarded(
        h, "nativeEval",
        [&]() -> std::string {
            toy::js::EvalResult r = h->tab->eval(src);
            if (!r.ok) return "Error: " + (r.error.empty() ? std::string("evaluation failed")
                                                          : r.error);
            return value_to_display(*h->tab, r.value);
        },
        std::string("Error: native exception during eval"));
    return to_jstring(env, out);
}

JNIEXPORT jint JNICALL Java_com_example_cn_ToyEngine_nativeFontCount(
    JNIEnv* /*env*/, jclass /*cls*/) {
    try {
        return static_cast<jint>(std::min<size_t>(cached_font_count(), 0x7FFFFFFFu));
    } catch (...) {
        return 0;
    }
}

JNIEXPORT jstring JNICALL Java_com_example_cn_ToyEngine_nativeTlsBackend(
    JNIEnv* env, jclass /*cls*/) {
    std::string backend;
    try {
        backend = toy::net::runtime_openssl_version();
    } catch (const std::exception& e) {
        backend = std::string("Android TLS bridge error: ") + e.what();
    }
    return to_jstring(env, backend);
}

}  // extern "C"
