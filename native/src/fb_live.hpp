#pragma once
#include <atomic>
#include <chrono>

namespace fb {

// Keep the nominal cadence through small scheduling delays. After a long
// send, sample the newest frame immediately instead of sleeping another
// period. A late wakeup must not cause a burst of back-to-back samples.
constexpr auto next_live_sample(std::chrono::steady_clock::time_point due,
                                std::chrono::steady_clock::time_point sampled,
                                std::chrono::steady_clock::time_point sent,
                                std::chrono::microseconds interval) noexcept {
    auto next = due + interval;
    if (next < sampled + interval / 2) next = sampled + interval / 2;
    return next < sent ? sent : next;
}

// A single reservation covers both the UI shutter and the HTTP request.
// No second command can be accepted while the UI thread is blocked in capture.
class LiveShutter {
    enum class State { Ready, Requested, Capturing };
    std::atomic<State> state_{State::Ready};

public:
    bool request() noexcept {
        State expected = State::Ready;
        return state_.compare_exchange_strong(expected, State::Requested);
    }
    bool begin(bool remote) noexcept {
        State expected = remote ? State::Requested : State::Ready;
        return state_.compare_exchange_strong(expected, State::Capturing);
    }
    void finish() noexcept { state_ = State::Ready; }
    bool requested() const noexcept { return state_.load() == State::Requested; }
    bool busy() const noexcept { return state_.load() != State::Ready; }
};

}  // namespace fb
