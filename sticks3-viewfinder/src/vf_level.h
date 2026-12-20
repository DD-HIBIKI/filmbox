#pragma once
#include "vf_axes.h"
#include <cmath>
#include <stdint.h>

namespace vflevel {

// Singularity-free 3D unit-up-vector 6-axis complementary filter (with 3-axis EMA fallback),
// overhead flatlay bullseye (>70 deg / <65 deg hysteresis), and automatic portrait switching
// (+-90 deg with 10 deg hysteresis matching FilmBox native fb_imu.hpp).
struct Fusion {
    static constexpr float kRadToDeg = 57.2957795f;
    static constexpr float kDegToRad = 0.0174532925f;
    static constexpr float kOverheadEnterDeg = 70.0f;
    static constexpr float kOverheadExitDeg = 65.0f;
    static constexpr float kPortraitEnterMinDeg = 60.0f;
    static constexpr float kPortraitEnterMaxDeg = 120.0f;
    static constexpr float kPortraitExitMinDeg = 50.0f;
    static constexpr float kPortraitExitMaxDeg = 130.0f;

    bool initialized = false;
    float upx = 0.0f, upy = 1.0f, upz = 0.0f;
    float bix = 0.0f, biy = 0.0f, biz = 0.0f;
    bool overhead = false;
    bool locked = false;
    bool valid = false;
    int portrait = 0;  // 0 = landscape, +1 = portrait CW (+90 deg), -1 = portrait CCW (-90 deg)
    float lastRawRoll = 0.0f;
    float rollDeg = 0.0f;
    float pitchDeg = 0.0f;
    float flatXDeg = 0.0f;
    float flatYDeg = 0.0f;
    float rawAccel[3] = {0.0f, 0.0f, 0.0f};
    float rawGyro[3] = {0.0f, 0.0f, 0.0f};

    static float clampf(float v, float lo, float hi) {
        return v < lo ? lo : (v > hi ? hi : v);
    }

    static float wrapDeg(float d) {
        while (d > 180.0f) d -= 360.0f;
        while (d < -180.0f) d += 360.0f;
        return d;
    }

    void reset() {
        initialized = false;
        upx = 0.0f;
        upy = 1.0f;
        upz = 0.0f;
        bix = biy = biz = 0.0f;
        overhead = locked = valid = false;
        portrait = 0;
        lastRawRoll = 0.0f;
        rollDeg = pitchDeg = flatXDeg = flatYDeg = 0.0f;
    }

    // Step filter with M5Unified accelerometer (in g) and optional gyroscope (in deg/s).
    void step(const AxisMap &axisMap,
              float rollOffsetDeg,
              float pitchOffsetDeg,
              float ax, float ay, float az,
              float gx, float gy, float gz,
              bool hasGyro,
              float dtSec) {
        rawAccel[0] = ax; rawAccel[1] = ay; rawAccel[2] = az;
        rawGyro[0] = gx; rawGyro[1] = gy; rawGyro[2] = gz;

        const float v[3] = {ax, ay, az};
        const float gv[3] = {gx, gy, gz};
        const float ux0 = axisMap.component(v, 0);
        const float uy0 = axisMap.component(v, 1);
        const float uz0 = axisMap.component(v, 2);
        const float amag = std::sqrt(ux0 * ux0 + uy0 * uy0 + uz0 * uz0);
        if (!std::isfinite(amag) || amag < 0.3f) return;
        const float uax = ux0 / amag, uay = uy0 / amag, uaz = uz0 / amag;

        float wx = 0.0f, wy = 0.0f, wz = 0.0f;
        if (hasGyro) {
            wx = axisMap.component(gv, 0) * kDegToRad;
            wy = axisMap.component(gv, 1) * kDegToRad;
            wz = axisMap.component(gv, 2) * kDegToRad;
        }
        const float dt = clampf(dtSec, 0.001f, 0.20f);

        if (!initialized) {
            upx = uax; upy = uay; upz = uaz;
            initialized = true;
        } else if (hasGyro) {
            const float cx = (wy - biy) * upz - (wz - biz) * upy;
            const float cy = (wz - biz) * upx - (wx - bix) * upz;
            const float cz = (wx - bix) * upy - (wy - biy) * upx;
            float px = upx - cx * dt;
            float py = upy - cy * dt;
            float pz = upz - cz * dt;
            const float pm = std::sqrt(px * px + py * py + pz * pz);
            if (pm > 1e-6f) { px /= pm; py /= pm; pz /= pm; }

            const float gErr = std::fabs(amag - 1.0f);
            const float beta = (gErr < 0.25f) ? 0.045f : 0.008f;
            float fx = px * (1.0f - beta) + uax * beta;
            float fy = py * (1.0f - beta) + uay * beta;
            float fz = pz * (1.0f - beta) + uaz * beta;
            const float fm = std::sqrt(fx * fx + fy * fy + fz * fz);
            if (fm > 1e-6f) { upx = fx / fm; upy = fy / fm; upz = fz / fm; }

            const float wmag = std::sqrt(wx * wx + wy * wy + wz * wz);
            const float udiff = std::sqrt((uax - upx) * (uax - upx) +
                                          (uay - upy) * (uay - upy) +
                                          (uaz - upz) * (uaz - upz));
            if (gErr < 0.08f && wmag < 0.06f && udiff < 0.03f) {
                constexpr float kBiasAlpha = 0.003f, kMaxBias = 0.15f;
                bix = clampf(bix + (wx - bix) * kBiasAlpha, -kMaxBias, kMaxBias);
                biy = clampf(biy + (wy - biy) * kBiasAlpha, -kMaxBias, kMaxBias);
                biz = clampf(biz + (wz - biz) * kBiasAlpha, -kMaxBias, kMaxBias);
            }
        } else {
            const float dot = clampf(upx * uax + upy * uay + upz * uaz, -1.0f, 1.0f);
            const float deltaDeg = std::acos(dot) * kRadToDeg;
            const float t = clampf((deltaDeg - 1.5f) / 12.0f, 0.0f, 1.0f);
            const float alpha = 0.16f + t * 0.30f;
            float fx = upx * (1.0f - alpha) + uax * alpha;
            float fy = upy * (1.0f - alpha) + uay * alpha;
            float fz = upz * (1.0f - alpha) + uaz * alpha;
            const float fm = std::sqrt(fx * fx + fy * fy + fz * fz);
            if (fm > 1e-6f) { upx = fx / fm; upy = fy / fm; upz = fz / fm; }
        }

        const float xyNorm = std::sqrt(upx * upx + upy * upy);
        const float rawPitch = std::atan2(-upz, xyNorm) * kRadToDeg;
        const float pitch = clampf(rawPitch - pitchOffsetDeg, -90.0f, 90.0f);

        float rawRoll = lastRawRoll;
        if (xyNorm > 0.05f) {
            rawRoll = wrapDeg(std::atan2(-upx, upy) * kRadToDeg - rollOffsetDeg);
            lastRawRoll = rawRoll;
        }

        const float absZ = std::fabs(upz) > 0.05f ? std::fabs(upz) : 0.05f;
        const float flatX = clampf(std::atan2(-upx, absZ) * kRadToDeg - rollOffsetDeg, -45.0f, 45.0f);
        const float flatY = clampf(std::atan2(-upy, absZ) * kRadToDeg - pitchOffsetDeg, -45.0f, 45.0f);

        const float absPitch = std::fabs(pitch);
        if (!overhead && absPitch > kOverheadEnterDeg) {
            overhead = true;
            locked = false;
        } else if (overhead && absPitch < kOverheadExitDeg) {
            overhead = false;
            locked = false;
        }

        if (!overhead && xyNorm > 0.05f) {
            int nextPortrait = portrait;
            if (portrait == 1) {
                if (rawRoll < kPortraitExitMinDeg || rawRoll > kPortraitExitMaxDeg) nextPortrait = 0;
            } else if (portrait == -1) {
                if (rawRoll > -kPortraitExitMinDeg || rawRoll < -kPortraitExitMaxDeg) nextPortrait = 0;
            }
            if (nextPortrait == 0) {
                if (rawRoll >= kPortraitEnterMinDeg && rawRoll <= kPortraitEnterMaxDeg) nextPortrait = 1;
                else if (rawRoll <= -kPortraitEnterMinDeg && rawRoll >= -kPortraitEnterMaxDeg) nextPortrait = -1;
            }
            if (nextPortrait != portrait) {
                portrait = nextPortrait;
                locked = false;
            }
        }

        const float roll = (portrait == 1)
                               ? wrapDeg(rawRoll - 90.0f)
                               : ((portrait == -1) ? wrapDeg(rawRoll + 90.0f) : rawRoll);

        if (overhead) {
            const float err = std::sqrt(flatX * flatX + flatY * flatY);
            if (!locked && err <= 1.5f) locked = true;
            else if (locked && err > 2.2f) locked = false;
        } else {
            const float ar = std::fabs(roll), ap = std::fabs(pitch);
            if (!locked && ar <= 1.2f && ap <= 1.5f) locked = true;
            else if (locked && (ar > 1.8f || ap > 2.2f)) locked = false;
        }

        valid = true;
        rollDeg = roll;
        pitchDeg = pitch;
        flatXDeg = flatX;
        flatYDeg = flatY;
    }
};

}  // namespace vflevel
