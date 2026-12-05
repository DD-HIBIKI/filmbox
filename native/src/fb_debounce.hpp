#pragma once
// FilmBox Native — debounced settings persistence timer.
// Derived from CyberCam Native v0.8.1 settings_debounce.hpp (MIT).

#include <chrono>

namespace fb {

class SettingsDebounce {
public:
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;

    bool pending() const { return dirty_; }

    void mark(Time t) {
        if (!dirty_) first_ = t;
        last_ = t;
        dirty_ = true;
    }

    bool due(Time t) const {
        return dirty_ && t >= retry_ &&
               (t - last_ >= std::chrono::seconds(1) || t - first_ >= std::chrono::seconds(5));
    }

    void saved() {
        dirty_ = false;
        retry_ = Time::min();
    }

    void failed(Time t) {
        retry_ = t + std::chrono::seconds(2);
    }

private:
    bool dirty_ = false;
    Time first_{};
    Time last_{};
    Time retry_ = Time::min();
};

}  // namespace fb
