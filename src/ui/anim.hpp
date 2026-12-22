#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>

namespace ui {

using Clock = std::chrono::steady_clock;
using TimePoint = Clock::time_point;

// Smooth ease-out cubic tween. Reports active() so the event loop only ticks
// at 60 FPS while animating, and drops to 0% CPU when idle.
class Tween {
public:
    explicit Tween(float initial = 0.0f)
        : start_(initial), target_(initial), current_(initial) {}

    void animate_to(float target, float duration_ms, TimePoint now = Clock::now()) {
        if (std::fabs(target - target_) < 0.0001f && !active_) return;
        start_ = current_;
        target_ = target;
        start_time_ = now;
        duration_ms_ = std::max(1.0f, duration_ms);
        active_ = true;
    }

    void snap(float value) {
        start_ = target_ = current_ = value;
        active_ = false;
    }

    void update(TimePoint now) {
        if (!active_) return;
        float elapsed = std::chrono::duration<float, std::milli>(now - start_time_).count();
        float t = std::clamp(elapsed / duration_ms_, 0.0f, 1.0f);
        // Ease-out cubic: snappy start, silky settle
        float eased = 1.0f - std::pow(1.0f - t, 3.0f);
        current_ = start_ + (target_ - start_) * eased;
        if (t >= 1.0f) {
            current_ = target_;
            active_ = false;
        }
    }

    float value() const { return current_; }
    float target() const { return target_; }
    bool active() const { return active_; }

private:
    float start_ = 0.0f;
    float target_ = 0.0f;
    float current_ = 0.0f;
    float duration_ms_ = 140.0f;
    TimePoint start_time_{};
    bool active_ = false;
};

} // namespace ui
