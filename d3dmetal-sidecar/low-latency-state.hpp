#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>

#include "state/sidecar-state.h"

namespace yaagl::latency {

// Two-frame Present admission with LatencyFleX input pacing, implemented by
// the Rust state crate (state/src/latency.rs). The native owner must retire a
// chain only after its completion callbacks drain. A non-advancing Present
// must not produce its own completion callback. Callbacks for other Presents
// can race with begin/finish and can arrive out of order.
class Limiter final {
public:
    using Token = std::shared_ptr<yaagl_latency_present>;
    using Snapshot = yaagl_latency_snapshot;

    explicit Limiter(bool force = false) : limiter_(yaagl_latency_create(force)) {}
    ~Limiter() { yaagl_latency_destroy(limiter_); }
    Limiter(const Limiter&) = delete;
    Limiter& operator=(const Limiter&) = delete;

    void configure(void* device, bool enabled) { yaagl_latency_configure(limiter_, device, enabled); }
    bool enabled(void* device) { return yaagl_latency_enabled(limiter_, device); }
    bool sleep(void* device) { return yaagl_latency_sleep(limiter_, device); }
    void exclude(void* device) { yaagl_latency_exclude(limiter_, device); }
    void testPresent(void* device) { yaagl_latency_test_present(limiter_, device); }

    // closesFrame is false only for an interpolated Present that precedes its
    // frame's real Present.
    Token begin(void* device, void* swapchain, bool closesFrame = true) {
        auto* present = yaagl_latency_begin(limiter_, device, swapchain, closesFrame);
        return present ? Token(present, &yaagl_latency_token_release) : Token();
    }

    void finish(const Token& token, bool advanced, bool allowWait = true) {
        if (token) yaagl_latency_finish(limiter_, token.get(), advanced, allowWait);
    }

    void complete(void* swapchain) { yaagl_latency_complete(limiter_, swapchain); }
    void retire(void* swapchain) { yaagl_latency_retire(limiter_, swapchain); }
    void destroy(void* device) { yaagl_latency_destroy_device(limiter_, device); }
    Snapshot snapshot(void* device) { return yaagl_latency_read_snapshot(limiter_, device); }

    // Allows tests/diagnostics to subscribe before triggering a wakeup.
    bool waitForWaiters(void* device, std::size_t count, std::chrono::milliseconds timeout) {
        // A negative timeout checks the predicate once, as condition_variable::wait_for does.
        return yaagl_latency_wait_for_waiters(limiter_, device, count,
            static_cast<std::uint64_t>(std::max<std::chrono::milliseconds::rep>(timeout.count(), 0)));
    }

private:
    yaagl_latency* limiter_;
};

} // namespace yaagl::latency
