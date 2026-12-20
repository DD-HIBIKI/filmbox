// Deterministic LIVE timing checks without opening a camera or LAN socket.
#include "fb_live.hpp"
#include <cassert>

int main() {
    using namespace std::chrono;
    using fb::next_live_sample;
    const auto due = steady_clock::time_point{} + 1s;
    fb::LiveOsd osd;
    assert(osd.headers(due).empty());
    osd.show("EV +0.3", due);
    assert(osd.headers(due + 1999ms) == "X-FilmBox-Notice: EV +0.3\r\n");
    osd.show("WB DAYLIGHT", due + 1s);
    assert(osd.headers(due + 2s) == "X-FilmBox-Notice: WB DAYLIGHT\r\n");
    assert(osd.headers(due + 3s).empty());
    osd.show("  film\r\nFake: test ", due);
    assert(osd.headers(due) == "X-FilmBox-Notice: FILM FAKE TEST\r\n");
    osd.show("ABCDEFGHIJKLMNOPQRSTUVWXYZ MORE", due);
    assert(osd.headers(due) == "X-FilmBox-Notice: ABCDEFGHIJKLMNOPQRSTUVW...\r\n");
    for (int n : {-1, 0, 19, 20, 21, 100}) {
        osd.battery(n);
        const auto header = osd.headers(due + 2s);
        if (n < 0 || n > 20) assert(header.empty());
        else assert(header == "X-FilmBox-Battery: " + std::to_string(n) + "\r\n");
    }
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
