// Host test for StickS3 waist-level IMU axis mapping under M5Unified 0.3.1 (-y,+z,-x).
#include "../src/vf_axes.h"
#include <cassert>
#include <cmath>
#include <cstdio>

static void checkMount(const vflevel::AxisMap &map) {
    // M5Unified 0.3.1 applies X=+Y_raw, Y=-X_raw, Z=+Z_raw on M5StickS3.
    // Equivalent to measured right-side-up and lens-up samples:
    const float rightUp[] = {0.010f, -0.400f, 0.915f};
    const float lensUp[] = {0.679f, 0.004f, 0.722f};
    const float flat[] = {0.0f, 0.0f, 1.0f};
    assert(map.component(flat, 1) == 1.0f);
    assert(map.component(rightUp, 0) > 0.39f);
    assert(std::abs(map.component(rightUp, 2)) < 0.02f);
    assert(map.component(lensUp, 2) < -0.67f);
    assert(std::abs(map.component(lensUp, 0)) < 0.01f);
}

int main() {
    using vflevel::loadAxes;
    checkMount(loadAxes(""));
    checkMount(loadAxes("-y,+z,-x"));
    checkMount(loadAxes("bad"));
    checkMount(loadAxes("x,x,z"));

    const float axes[] = {1.0f, 2.0f, 3.0f};
    auto custom = loadAxes("+y,-x,+z");
    assert(custom.component(axes, 0) == 2.0f && custom.component(axes, 1) == -1.0f);
    std::puts("vf_axes_test PASSED");
    return 0;
}
