#pragma once
#include <ctype.h>
#include <string.h>

namespace vflevel {

struct AxisMap {
    int idx[3] = {0, 1, 2};
    float sign[3] = {1.0f, 1.0f, 1.0f};

    float component(const float raw[3], int axis) const {
        return raw[idx[axis]] * sign[axis];
    }
};

inline bool parseAxes(const char *spec, AxisMap &out) {
    if (!spec) return false;
    AxisMap tmp;
    bool used[3] = {false, false, false};
    const char *p = spec;
    for (int axis = 0; axis < 3; ++axis) {
        while (*p == ' ' || *p == ',') ++p;
        float sgn = 1.0f;
        if (*p == '+') ++p;
        else if (*p == '-') { sgn = -1.0f; ++p; }
        char ch = static_cast<char>(tolower(static_cast<unsigned char>(*p++)));
        int src = ch == 'x' ? 0 : ch == 'y' ? 1 : ch == 'z' ? 2 : -1;
        if (src < 0 || used[src]) return false;
        used[src] = true;
        tmp.idx[axis] = src;
        tmp.sign[axis] = sgn;
        while (*p == ' ') ++p;
        if (axis < 2) {
            if (*p != ',' && *p != ' ') return false;
            while (*p == ',' || *p == ' ') ++p;
        }
    }
    while (*p == ' ') ++p;
    if (*p) return false;
    out = tmp;
    return true;
}

// Waist-level mount: screen facing up, USB-C port on the right (top of StickS3 on the left).
// M5Unified >= 0.3.1 applies the StickS3 BMI270 internal fix (X=+Y_raw, Y=-X_raw, Z=+Z_raw),
// so camera Right = -y, Up = +z, Out (toward photographer) = -x (right-handed, det=+1).
constexpr char waistAxes[] = "-y,+z,-x";

inline AxisMap loadAxes(const char *custom) {
    AxisMap map;
    if (custom && *custom && parseAxes(custom, map)) return map;
    parseAxes(waistAxes, map);
    return map;
}

}  // namespace vflevel
