// Shared steady-clock deadline & non-blocking poll() helpers for HTTP/HTTPS.
#pragma once

#include <poll.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace toy::net::detail {

using NetClock = std::chrono::steady_clock;

inline int remaining_ms(NetClock::time_point deadline) {
    const auto now = NetClock::now();
    if (now >= deadline) return 0;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    return static_cast<int>(std::clamp<int64_t>(ms, 1, 1 << 28));
}

// Waits until `fd` signals `events` (POLLIN / POLLOUT) before `deadline`.
// Returns true when poll() reports readiness. POLLERR/POLLHUP are intentionally
// left for the subsequent non-blocking read/write/connect call to interpret
// (POLLIN|POLLHUP still has unread bytes to drain before EOF); POLLNVAL is fatal.
// EINTR retries against the SAME absolute deadline, so signals cannot extend it.
inline bool poll_until(int fd, short events, NetClock::time_point deadline,
                       std::string_view what, std::string& err) {
    for (;;) {
        const int ms = remaining_ms(deadline);
        if (ms == 0) {
            err = std::string(what) + " timed out";
            return false;
        }
        pollfd pfd{fd, events, 0};
        const int pr = ::poll(&pfd, 1, ms);
        if (pr > 0) {
            if ((pfd.revents & POLLNVAL) != 0) {
                err = std::string(what) + " failed: invalid socket descriptor";
                return false;
            }
            return true;
        }
        if (pr == 0) {
            err = std::string(what) + " timed out";
            return false;
        }
        if (errno == EINTR) continue;
        err = std::string(what) + " poll failed: " + std::strerror(errno);
        return false;
    }
}

}  // namespace toy::net::detail
