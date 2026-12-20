#pragma once
#include <atomic>
#include <chrono>
#include <string>
#include <string_view>

namespace fb {

// The camera owns the two-second lifetime. Reconnecting viewers get only
// current hints, and a slow/stopped preview can still update its overlays.
class LiveOsd {
    using Clock = std::chrono::steady_clock;
    Clock::time_point until_{};
    std::string text_;
    int battery_ = -1;

public:
    void show(std::string_view label, Clock::time_point now) {
        // LUT names can be user supplied. Restrict both HTTP and the StickS3
        // pixel font to a single displayable line, including the ellipsis.
        text_.clear();
        for (char c : label) {
            if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
            if (!(c >= 'A' && c <= 'Z') && !(c >= '0' && c <= '9') &&
                c != '.' && c != '+' && c != '-') c = ' ';
            if (c == ' ' && (text_.empty() || text_.back() == ' ')) continue;
            if (text_.size() == 26) {
                text_.replace(23, 3, "...");
                break;
            }
            text_ += c;
        }
        if (!text_.empty() && text_.back() == ' ') text_.pop_back();
        if (text_.empty()) text_ = "LUT";
        until_ = now + std::chrono::seconds(2);
    }
    void battery(int pct) { battery_ = pct; }
    std::string headers(Clock::time_point now) const {
        std::string result;
        if (now < until_) result = "X-FilmBox-Notice: " + text_ + "\r\n";
        if (battery_ >= 0 && battery_ <= 20)
            result += "X-FilmBox-Battery: " + std::to_string(battery_) + "\r\n";
        return result;
    }
};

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
