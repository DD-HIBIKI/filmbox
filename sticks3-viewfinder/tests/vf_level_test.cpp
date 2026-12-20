// Host test for StickS3 6-axis level fusion (landscape, auto portrait +-90, overhead >70).
#include "../src/vf_level.h"
#include <cassert>
#include <cmath>
#include <cstdio>

static void bodyToWaistRaw(float bx, float by, float bz, float &ax, float &ay, float &az) {
    // Inverse of M5Unified 0.3.1 waistAxes "-y,+z,-x": bx=-ay, by=+az, bz=-ax -> ax=-bz, ay=-bx, az=by
    ax = -bz;
    ay = -bx;
    az = by;
}

static void makeRawAcc(float rawRollDeg, float pitchDeg, float &ax, float &ay, float &az) {
    const float rr = rawRollDeg * vflevel::Fusion::kDegToRad;
    const float pr = pitchDeg * vflevel::Fusion::kDegToRad;
    const float xy = std::cos(pr);
    bodyToWaistRaw(-xy * std::sin(rr), xy * std::cos(rr), -std::sin(pr), ax, ay, az);
}

int main() {
    vflevel::AxisMap map = vflevel::loadAxes("");
    vflevel::Fusion f;
    float ax, ay, az;

    // 1. Flat waist-level landscape (raw = 0,0,1) -> locked green, portrait=0
    makeRawAcc(0.0f, 0.0f, ax, ay, az);
    f.step(map, 0.0f, 0.0f, ax, ay, az, 0, 0, 0, true, 0.02f);
    assert(f.valid && !f.overhead && f.portrait == 0 && f.locked);
    assert(std::fabs(f.rollDeg) < 0.05f && std::fabs(f.pitchDeg) < 0.05f);

    // 2. Cold start in Portrait CW (+90 deg) & Portrait CCW (-90 deg)
    f.reset();
    makeRawAcc(90.0f, 0.0f, ax, ay, az);
    f.step(map, 0.0f, 0.0f, ax, ay, az, 0, 0, 0, true, 0.02f);
    assert(f.valid && !f.overhead && f.portrait == 1 && f.locked);
    assert(std::fabs(f.rollDeg) < 0.05f && std::fabs(f.pitchDeg) < 0.05f);

    f.reset();
    makeRawAcc(-90.0f, 0.0f, ax, ay, az);
    f.step(map, 0.0f, 0.0f, ax, ay, az, 0, 0, 0, true, 0.02f);
    assert(f.valid && !f.overhead && f.portrait == -1 && f.locked);
    assert(std::fabs(f.rollDeg) < 0.05f && std::fabs(f.pitchDeg) < 0.05f);

    // 3. Relative roll/pitch in Portrait CW (+97 deg raw -> +7 deg CW, +5 deg pitch) & calibration offset
    f.reset();
    makeRawAcc(97.0f, 5.0f, ax, ay, az);
    f.step(map, 0.0f, 0.0f, ax, ay, az, 0, 0, 0, true, 0.02f);
    assert(f.portrait == 1 && !f.locked);
    assert(std::fabs(f.rollDeg - 7.0f) < 0.1f && std::fabs(f.pitchDeg - 5.0f) < 0.1f);
    f.step(map, 7.0f, 5.0f, ax, ay, az, 0, 0, 0, true, 0.02f);
    assert(f.portrait == 1 && f.locked && std::fabs(f.rollDeg) < 0.1f && std::fabs(f.pitchDeg) < 0.1f);

    // 4. Portrait hysteresis (enter 60..120, stay 50..130, exit <50 or >130)
    auto settle = [&](float rr, float pp = 0.0f) {
        makeRawAcc(rr, pp, ax, ay, az);
        for (int i = 0; i < 45; ++i) {
            f.step(map, 0.0f, 0.0f, ax, ay, az, 0, 0, 0, false, 0.02f);
        }
    };
    f.reset();
    settle(0.0f);
    assert(f.portrait == 0 && f.locked);
    settle(55.0f);
    assert(f.portrait == 0);
    settle(65.0f);
    assert(f.portrait == 1);
    settle(55.0f);
    assert(f.portrait == 1);   // held by 10-deg hysteresis
    settle(45.0f);
    assert(f.portrait == 0);

    // Upside down (180 deg) never falsely locks green
    settle(90.0f);
    assert(f.portrait == 1 && f.locked);
    settle(180.0f);
    assert(f.portrait == 0 && !f.locked);

    // 5. Overhead bullseye hysteresis (>70 enter, <65 exit)
    f.reset();
    settle(0.0f, -68.0f);
    assert(!f.overhead);
    settle(0.0f, -73.0f);
    assert(f.overhead);
    settle(0.0f, -68.0f);
    assert(f.overhead);
    settle(0.0f, -62.0f);
    assert(!f.overhead);

    std::puts("vf_level_test PASSED");
    return 0;
}
