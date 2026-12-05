// Locale-independent CSS <number> -> IEEE-754 binary64 conversion.
//
// std::from_chars(double&) is used wherever the standard library actually ships it.
// Android NDK <= r27 (libc++ 18) omits <__charconv/from_chars_floating_point.h> entirely, and
// older Apple libc++ releases lack floating-point from_chars as well.
//
// Those builds use strtod_l with an explicit "C" locale (POSIX / Bionic API 21+):
//   * locale-independent, round-to-nearest binary64 (same conversion rules as from_chars);
//   * zero heap allocation for numbers < 128 chars (unlike istringstream);
//   * unlike libc++'s num_get (which sets failbit on ANY ERANGE, including valid subnormals),
//     non-zero subnormal results succeed exactly as in std::from_chars, while overflow to inf
//     and non-zero literals rounding all the way to zero are rejected as result_out_of_range.
// Define TOY_FORCE_FALLBACK_FROM_CHARS=1 to exercise this exact path on desktop hosts (CI/tests).
#pragma once

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string_view>
#if __has_include(<version>)
#include <version>
#endif

#if defined(TOY_FORCE_FALLBACK_FROM_CHARS)
#define TOY_HAS_FLOAT_FROM_CHARS 0
#elif defined(_LIBCPP_VERSION)
#if __has_include(<__charconv/from_chars_floating_point.h>)
#define TOY_HAS_FLOAT_FROM_CHARS 1
#else
#define TOY_HAS_FLOAT_FROM_CHARS 0
#endif
#elif defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L && \
    (!defined(_GLIBCXX_RELEASE) || _GLIBCXX_RELEASE >= 11)
#define TOY_HAS_FLOAT_FROM_CHARS 1
#else
#define TOY_HAS_FLOAT_FROM_CHARS 0
#endif

#if TOY_HAS_FLOAT_FROM_CHARS
#include <charconv>
#include <system_error>
#else
#include <string>
#if defined(__APPLE__)
#include <xlocale.h>
#else
#include <locale.h>
#endif
#endif

namespace toy::util {

// `repr` must be an already-scanned CSS number without a leading '+' ([-]?digits[.digits][eE[+-]digits]).
// Returns false on out-of-range / non-finite / trailing characters; caller substitutes 0.0.
inline bool parse_css_number_exact(std::string_view repr, double& out) {
    if (repr.empty()) return false;
#if TOY_HAS_FLOAT_FROM_CHARS
    double v = 0.0;
    const auto [ptr, ec] = std::from_chars(repr.data(), repr.data() + repr.size(), v);
    if (ec != std::errc{} || ptr != repr.data() + repr.size() || !std::isfinite(v)) return false;
    out = v;
    return true;
#else
    struct CLocale {
        locale_t loc = ::newlocale(LC_ALL_MASK, "C", static_cast<locale_t>(nullptr));
        ~CLocale() {
            if (loc) ::freelocale(loc);
        }
    };
    static const CLocale c_locale;
    if (!c_locale.loc) return false;

    char stack_buf[128];
    std::string heap_buf;
    const char* begin = nullptr;
    if (repr.size() < sizeof(stack_buf)) {
        std::memcpy(stack_buf, repr.data(), repr.size());
        stack_buf[repr.size()] = '\0';
        begin = stack_buf;
    } else {
        heap_buf.assign(repr);
        begin = heap_buf.c_str();
    }
    char* end = nullptr;
    const double v = ::strtod_l(begin, &end, c_locale.loc);
    if (end != begin + repr.size() || !std::isfinite(v)) return false;
    // A non-zero MANTISSA underflowing all the way to +/-0.0 is reported as
    // std::errc::result_out_of_range by std::from_chars; match that (including +0.0 sign) exactly.
    // Only inspect the mantissa: "0e400" / "-0e-400" are exact signed zeros, not underflow.
    if (v == 0.0 &&
        repr.substr(0, repr.find_first_of("eE")).find_first_of("123456789") !=
            std::string_view::npos) {
        return false;
    }
    out = v;
    return true;
#endif
}

}  // namespace toy::util
