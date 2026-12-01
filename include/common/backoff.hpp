#pragma once
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <random>
#include <stop_token>

namespace common {

/// Returns a random delay between half of the base and the full base.
inline std::chrono::milliseconds jitter(std::chrono::milliseconds base) {
    thread_local std::mt19937_64 rng{std::random_device{}()};
    std::uniform_int_distribution<std::chrono::milliseconds::rep> dist(
        base.count() / 2, base.count());
    return std::chrono::milliseconds{dist(rng)};
}

/// Waits for the duration unless a stop request interrupts it.
/// @return false if interrupted by a stop request.
inline bool sleepInterruptible(const std::stop_token& st,
                               std::chrono::milliseconds d) {
    std::mutex m;
    std::condition_variable_any cv;
    std::unique_lock lock{m};
    cv.wait_for(lock, st, d, [] { return false; });
    return !st.stop_requested();
}

/// Produces capped exponential delays with jitter for retry loops.
class Backoff {
    std::chrono::milliseconds initial_, max_, current_;

   public:
    /// @param initial First delay and delay restored by reset().
    /// @param max Upper bound for the exponential delay before jitter.
    explicit Backoff(
        std::chrono::milliseconds initial = std::chrono::seconds{1},
        std::chrono::milliseconds max = std::chrono::seconds{60})
        : initial_(initial), max_(max), current_(initial) {}

    void reset() noexcept { current_ = initial_; }

    /// Returns the current delay with jitter, then doubles the next delay up
    /// to the configured maximum.
    std::chrono::milliseconds next() {
        const auto d = jitter(current_);
        current_ = std::min(current_ * 2, max_);
        return d;
    }
};

}  // namespace common