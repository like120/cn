// Minimal zero-dependency unit test framework.
// Auto-registers TEST_CASE(...) functions across translation units.
#pragma once

#include <cmath>
#include <exception>
#include <functional>
#include <iostream>
#include <type_traits>
#include <utility>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace toy::test {

struct TestCase {
    std::string name;
    std::function<void()> fn;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> cases;
    return cases;
}

struct Registrar {
    Registrar(std::string name, std::function<void()> fn) {
        registry().push_back({std::move(name), std::move(fn)});
    }
};

struct AssertionFailure : std::exception {
    std::string message;
    explicit AssertionFailure(std::string msg) : message(std::move(msg)) {}
    const char* what() const noexcept override { return message.c_str(); }
};

struct Context {
    int checks = 0;
    std::string current;
};

inline Context& context() {
    static Context ctx;
    return ctx;
}

// Decay C-string literals to string_view so CHECK_EQ compares contents, not pointers,
// and own the evaluated operands by value (safe for rvalue optional::value(), etc.).
template <typename T>
auto normalize_operand(T&& value) {
    if constexpr (std::is_convertible_v<T, std::string_view> &&
                  !std::is_same_v<std::decay_t<T>, std::string> &&
                  !std::is_same_v<std::decay_t<T>, std::string_view>) {
        return std::string_view(value);
    } else {
        return std::decay_t<T>(std::forward<T>(value));
    }
}

template <typename T>
std::string stringify(const T& value) {
    if constexpr (requires(std::ostringstream& os) { os << value; }) {
        std::ostringstream os;
        os << value;
        return os.str();
    } else {
        return "<unprintable>";
    }
}

inline void fail(const char* file, int line, const std::string& msg) {
    std::ostringstream os;
    os << file << ":" << line << ": " << msg;
    throw AssertionFailure(os.str());
}

inline int run_all(std::string_view filter) {
    int passed = 0;
    int failed = 0;
    int skipped = 0;
    for (const auto& tc : registry()) {
        if (!filter.empty() && tc.name.find(filter) == std::string::npos) {
            ++skipped;
            continue;
        }
        context().current = tc.name;
        int before = context().checks;
        try {
            tc.fn();
            ++passed;
            std::cout << "[PASS] " << tc.name << " (" << (context().checks - before) << " checks)\n";
        } catch (const std::exception& e) {
            ++failed;
            std::cerr << "[FAIL] " << tc.name << "\n       " << e.what() << "\n";
        } catch (...) {
            ++failed;
            std::cerr << "[FAIL] " << tc.name << "\n       unknown exception\n";
        }
    }
    std::cout << "\nSummary: " << passed << " passed, " << failed << " failed, " << skipped
              << " filtered out, " << context().checks << " assertions.\n";
    return failed == 0 ? 0 : 1;
}

}  // namespace toy::test

#define TOY_CONCAT_INNER(a, b) a##b
#define TOY_CONCAT(a, b) TOY_CONCAT_INNER(a, b)

#define TEST_CASE(name)                                                                     \
    static void TOY_CONCAT(toy_test_fn_, __LINE__)();                                       \
    static ::toy::test::Registrar TOY_CONCAT(toy_test_reg_, __LINE__)(                      \
        name, &TOY_CONCAT(toy_test_fn_, __LINE__));                                         \
    static void TOY_CONCAT(toy_test_fn_, __LINE__)()

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        ++::toy::test::context().checks;                                                    \
        if (!(cond)) {                                                                      \
            ::toy::test::fail(__FILE__, __LINE__, "CHECK failed: " #cond);                  \
        }                                                                                   \
    } while (0)

#define CHECK_EQ(actual, expected)                                                          \
    do {                                                                                    \
        ++::toy::test::context().checks;                                                    \
        const auto toy_actual_ = ::toy::test::normalize_operand(actual);                    \
        const auto toy_expected_ = ::toy::test::normalize_operand(expected);                \
        if (!(toy_actual_ == toy_expected_)) {                                              \
            ::toy::test::fail(__FILE__, __LINE__,                                           \
                              std::string("CHECK_EQ failed: ") + #actual + " == " +         \
                                  #expected + "\n  actual:   " +                            \
                                  ::toy::test::stringify(toy_actual_) +                     \
                                  "\n  expected: " + ::toy::test::stringify(toy_expected_));\
        }                                                                                   \
    } while (0)

#define CHECK_NEAR(actual, expected, eps)                                                   \
    do {                                                                                    \
        ++::toy::test::context().checks;                                                    \
        const double toy_a_ = static_cast<double>(actual);                                  \
        const double toy_e_ = static_cast<double>(expected);                                \
        if (std::abs(toy_a_ - toy_e_) > (eps)) {                                            \
            ::toy::test::fail(__FILE__, __LINE__,                                           \
                              std::string("CHECK_NEAR failed: ") + #actual + " ~= " +       \
                                  #expected + " (actual=" + ::toy::test::stringify(toy_a_) +\
                                  ", expected=" + ::toy::test::stringify(toy_e_) + ")");    \
        }                                                                                   \
    } while (0)

#define CHECK_THROWS(stmt)                                                                  \
    do {                                                                                    \
        ++::toy::test::context().checks;                                                    \
        bool toy_threw_ = false;                                                            \
        try {                                                                               \
            (void)(stmt);                                                                   \
        } catch (...) {                                                                     \
            toy_threw_ = true;                                                              \
        }                                                                                   \
        if (!toy_threw_) {                                                                  \
            ::toy::test::fail(__FILE__, __LINE__, "CHECK_THROWS did not throw: " #stmt);    \
        }                                                                                   \
    } while (0)

// Fatal precondition variants (fail() throws AssertionFailure, aborting only this case).
// Useful before dereferencing a pointer/optional that subsequent checks rely on.
#define REQUIRE(cond) CHECK(cond)
#define REQUIRE_EQ(actual, expected) CHECK_EQ(actual, expected)
