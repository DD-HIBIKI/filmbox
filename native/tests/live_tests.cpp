// Deterministic LIVE timing checks without opening a camera or LAN socket.
#include "fb_live.hpp"
#include <cassert>

int main() {
    using namespace std::chrono;
    using fb::next_live_sample;
    const auto due = steady_clock::time_point{} + 1s;
    for (int fps : {1, 12, 15, 25}) {
        const auto period = microseconds(1000000 / fps);
        // A short delay (including waiting for a fresh preview) costs no long-term drift.
        assert(next_live_sample(due, due + 12ms, due + 15ms, period) == due + period);
        // A slow send must not add another idle period after the socket drains.
        const auto drained = due + 3 * period + 5ms;
        assert(next_live_sample(due, due, drained, period) == drained);
        assert(next_live_sample(drained, drained, drained + 1ms, period) == drained + period);
        // Waking up late differs from a slow send: avoid a second immediate sample.
        assert(next_live_sample(due, drained, drained + 2ms, period) == drained + period / 2);
    }

    fb::LiveShutter shutter;
    assert(shutter.request() && !shutter.begin(false));
    assert(shutter.begin(true) && !shutter.request());
    shutter.finish();
    assert(shutter.begin(false) && !shutter.request());
    shutter.finish();
    assert(!shutter.busy());
}
