#pragma once
#include <atomic>

namespace fb {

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
