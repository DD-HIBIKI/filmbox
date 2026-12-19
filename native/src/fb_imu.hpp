#pragma once
// FilmBox Native — Bosch BMI270 Linux IIO multi-axis IMU reader & 3D complementary filter.
// Zero third-party dependencies; compiles cleanly on Linux ARM64 (Cardputer Zero) and host tests.
//
// Design guarantees:
//   1. Dynamic IIO discovery (/sys/bus/iio/devices/iio:device*/name matching "bmi270",
//      with /dev/iio:device* diagnostics fallback — never hardcodes device0).
//   2. If no IMU is present or readable at startup, NEVER spawns a thread and degrades cleanly.
//   3. Low-priority background polling thread (50 Hz when active, sleeps on condition_variable
//      when inactive/paused) using pre-opened file descriptors + pread() so the 25 fps UI loop
//      never waits on I2C.
//   4. Singularity-free 3D unit-up-vector 6-axis complementary filter (gyro prediction +
//      magnitude-gated accelerometer correction), with automatic fallback to adaptive 3-axis
//      accelerometer EMA if gyroscope sysfs channels are unavailable.
//   5. Supports R-key 0/180 rotation sync, user zero-calibration offsets, level-lock hysteresis,
//      and |pitch| > 70 deg overhead bullseye auto-switch hysteresis (65/70 deg).

#include "fb_os.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fb {

inline constexpr float kImuRadToDeg = 57.29577951308232f;
inline constexpr float kImuDegToRad = 0.017453292519943295f;
inline constexpr float kImuGravity = 9.80665f;
// Standard BMI270 default +-2g scale (m/s^2 per LSB) if in_accel_scale is absent.
inline constexpr double kBmi270DefaultAccelScale = 9.80665 / 16384.0;

struct Vec3f {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

// Maps raw sensor (X, Y, Z) -> camera-body (+Right, +Up, +OutOfScreenTowardUser) in normal
// handheld orientation (settings.rotation == 180 on Cardputer Zero, where IMX219 is mounted
// 180 deg relative to the LCD).
// Can be overridden at runtime for hardware bring-up via FILMBOX_IMU_AXES, e.g. "+x,+y,+z"
// or "-y,+x,+z".
struct ImuAxisMap {
    std::array<int, 3> idx{0, 1, 2};
    std::array<float, 3> sign{1.0f, 1.0f, 1.0f};

    Vec3f apply(const Vec3f &raw) const noexcept {
        const float v[3] = {raw.x, raw.y, raw.z};
        return {
            v[idx[0]] * sign[0],
            v[idx[1]] * sign[1],
            v[idx[2]] * sign[2],
        };
    }

    static ImuAxisMap default_cardputer_zero() noexcept {
        // Cardputer Zero BMI270 PCB mounting (verified against M5CardputerZero-Compass
        // compass::mapBmi270ToScreen and real hardware readings):
        //   sensor +X = screen Down (-Up), sensor +Y = screen Right, sensor +Z = Out of Screen.
        // Right-handed rotation (det = +1) to camera-body (+Right, +Up, +OutOfScreen):
        //   body = (+raw.y, -raw.x, +raw.z), equivalent to FILMBOX_IMU_AXES="+y,-x,+z".
        return {{1, 0, 2}, {1.0f, -1.0f, 1.0f}};
    }

    static std::optional<ImuAxisMap> parse(std::string_view spec) noexcept {
        if (spec.empty()) return std::nullopt;
        ImuAxisMap out;
        std::array<bool, 3> used{false, false, false};
        size_t pos = 0;
        for (int axis = 0; axis < 3; ++axis) {
            while (pos < spec.size() && (spec[pos] == ' ' || spec[pos] == ',')) ++pos;
            if (pos >= spec.size()) return std::nullopt;
            float sgn = 1.0f;
            if (spec[pos] == '+') {
                ++pos;
            } else if (spec[pos] == '-') {
                sgn = -1.0f;
                ++pos;
            }
            if (pos >= spec.size()) return std::nullopt;
            char ch = static_cast<char>(std::tolower(static_cast<unsigned char>(spec[pos++])));
            int src = -1;
            if (ch == 'x') src = 0;
            else if (ch == 'y') src = 1;
            else if (ch == 'z') src = 2;
            else return std::nullopt;
            if (used[static_cast<size_t>(src)]) return std::nullopt;
            used[static_cast<size_t>(src)] = true;
            out.idx[static_cast<size_t>(axis)] = src;
            out.sign[static_cast<size_t>(axis)] = sgn;
            while (pos < spec.size() && spec[pos] == ' ') ++pos;
            if (axis < 2) {
                if (pos >= spec.size() || spec[pos] != ',') return std::nullopt;
                ++pos;
            }
        }
        while (pos < spec.size() && spec[pos] == ' ') ++pos;
        if (pos != spec.size()) return std::nullopt;
        return out;
    }

    static ImuAxisMap from_env_or_default() noexcept {
        if (const char *env = std::getenv("FILMBOX_IMU_AXES"); env && *env) {
            if (auto parsed = parse(env)) return *parsed;
        }
        return default_cardputer_zero();
    }
};

struct ImuPose {
    bool valid = false;
    bool locked = false;          // Level-locked (with hysteresis) -> green UI highlight
    bool overhead = false;        // |pitch| > 70 deg (hysteresis 65/70) -> Scheme C bullseye
    bool using_gyro = false;      // True when 6-axis complementary fusion is active
    int portrait = 0;             // 0 = landscape, +1 = portrait CW (+90 deg), -1 = portrait CCW (-90 deg)
    float roll_deg = 0.0f;        // Roll relative to active orientation (+ = CW from level)
    float pitch_deg = 0.0f;       // Horizon pitch (+ = lens tilted up; horizon shifts toward ground)
    float flat_x_deg = 0.0f;      // Overhead flatlay X tilt (+ = right side dipped)
    float flat_y_deg = 0.0f;      // Overhead flatlay Y tilt (+ = top/bottom plane tilt)
    Vec3f raw_accel_ms2{};        // Latest mapped body accel (m/s^2), useful for --diagnose
    Vec3f raw_gyro_rads{};        // Latest mapped body gyro (rad/s), useful for --diagnose
};

struct ImuDeviceInfo {
    bool available = false;
    bool has_gyro = false;
    std::string name;
    std::filesystem::path sysfs_dir;
    std::filesystem::path dev_node;  // /dev/iio:deviceX if present
    double accel_scale = kBmi270DefaultAccelScale;
    double gyro_scale = 0.0;
    std::string note;                // Human-readable diagnostic note when unavailable
};

// Singularity-free 3D unit-up-vector 6-axis complementary filter (with 3-axis EMA fallback).
// Pure math — deterministic and unit-testable on any platform.
class ImuFusion {
public:
    static constexpr float kOverheadEnterDeg = 70.0f;
    static constexpr float kOverheadExitDeg = 65.0f;
    static constexpr float kPortraitEnterMinDeg = 60.0f;
    static constexpr float kPortraitEnterMaxDeg = 120.0f;
    static constexpr float kPortraitExitMinDeg = 50.0f;
    static constexpr float kPortraitExitMaxDeg = 130.0f;
    static constexpr float kHorizonRollLockInDeg = 1.2f;
    static constexpr float kHorizonRollLockOutDeg = 1.8f;
    static constexpr float kHorizonPitchLockInDeg = 1.5f;
    static constexpr float kHorizonPitchLockOutDeg = 2.2f;
    static constexpr float kOverheadLockInDeg = 1.5f;
    static constexpr float kOverheadLockOutDeg = 2.2f;

    explicit ImuFusion(ImuAxisMap axis_map = ImuAxisMap::default_cardputer_zero()) noexcept
        : axis_map_(axis_map) {}

    void set_axis_map(ImuAxisMap m) noexcept { axis_map_ = m; }
    void set_rotation(int rotation) noexcept { rotation_ = (rotation == 0) ? 0 : 180; }
    void set_offsets(float roll_off_deg, float pitch_off_deg) noexcept {
        roll_offset_deg_ = std::clamp(roll_off_deg, -15.0f, 15.0f);
        pitch_offset_deg_ = std::clamp(pitch_off_deg, -15.0f, 15.0f);
    }

    void reset() noexcept {
        initialized_ = false;
        up_ = {0.0f, 1.0f, 0.0f};
        gyro_bias_ = {0.0f, 0.0f, 0.0f};
        overhead_ = false;
        locked_ = false;
        portrait_ = 0;
        last_raw_roll_deg_ = 0.0f;
        last_pose_ = {};
    }

    // Update filter with sensor-frame accelerometer (m/s^2) and optional gyroscope (rad/s).
    ImuPose update(const Vec3f &sensor_accel,
                   const Vec3f *sensor_gyro,
                   float dt_sec) noexcept {
        const Vec3f acc = axis_map_.apply(sensor_accel);
        const float amag = std::sqrt(acc.x * acc.x + acc.y * acc.y + acc.z * acc.z);
        if (!std::isfinite(amag) || amag < 0.5f) {
            return last_pose_;
        }
        const Vec3f u_acc{acc.x / amag, acc.y / amag, acc.z / amag};

        Vec3f gyro{};
        const bool have_gyro = (sensor_gyro != nullptr) &&
                               std::isfinite(sensor_gyro->x) &&
                               std::isfinite(sensor_gyro->y) &&
                               std::isfinite(sensor_gyro->z);
        if (have_gyro) {
            gyro = axis_map_.apply(*sensor_gyro);
        }

        const float dt = std::clamp(dt_sec, 0.001f, 0.20f);
        if (!initialized_) {
            up_ = u_acc;
            initialized_ = true;
        } else if (have_gyro) {
            // Subtract slowly tracked static gyro bias
            const float wx = gyro.x - gyro_bias_.x;
            const float wy = gyro.y - gyro_bias_.y;
            const float wz = gyro.z - gyro_bias_.z;

            // Kinematics of world-up vector in rotating body frame: du/dt = -w x u
            const float cx = wy * up_.z - wz * up_.y;
            const float cy = wz * up_.x - wx * up_.z;
            const float cz = wx * up_.y - wy * up_.x;
            Vec3f u_pred{
                up_.x - cx * dt,
                up_.y - cy * dt,
                up_.z - cz * dt,
            };
            normalize_in_place(u_pred);

            // Magnitude-gated accelerometer correction: strong trust near 1g, low trust under shock/motion.
            const float g_err = std::abs(amag - kImuGravity) / kImuGravity;
            const float beta = (g_err < 0.25f) ? 0.045f : 0.008f;
            Vec3f fused{
                u_pred.x * (1.0f - beta) + u_acc.x * beta,
                u_pred.y * (1.0f - beta) + u_acc.y * beta,
                u_pred.z * (1.0f - beta) + u_acc.z * beta,
            };
            normalize_in_place(fused);
            up_ = fused;

            // Gentle online static gyro bias adaptation when device is nearly still
            const float wmag = std::sqrt(gyro.x * gyro.x + gyro.y * gyro.y + gyro.z * gyro.z);
            const float udiff = std::sqrt((u_acc.x - up_.x) * (u_acc.x - up_.x) +
                                          (u_acc.y - up_.y) * (u_acc.y - up_.y) +
                                          (u_acc.z - up_.z) * (u_acc.z - up_.z));
            if (g_err < 0.08f && wmag < 0.06f && udiff < 0.03f) {
                constexpr float kBiasAlpha = 0.003f;
                constexpr float kMaxBias = 0.15f;
                gyro_bias_.x = std::clamp(gyro_bias_.x + (gyro.x - gyro_bias_.x) * kBiasAlpha, -kMaxBias, kMaxBias);
                gyro_bias_.y = std::clamp(gyro_bias_.y + (gyro.y - gyro_bias_.y) * kBiasAlpha, -kMaxBias, kMaxBias);
                gyro_bias_.z = std::clamp(gyro_bias_.z + (gyro.z - gyro_bias_.z) * kBiasAlpha, -kMaxBias, kMaxBias);
            }
        } else {
            // 3-axis accelerometer-only fallback: adaptive EMA (smooth when steady, snappy on big tilts)
            const float dot = std::clamp(up_.x * u_acc.x + up_.y * u_acc.y + up_.z * u_acc.z, -1.0f, 1.0f);
            const float delta_deg = std::acos(dot) * kImuRadToDeg;
            const float t = std::clamp((delta_deg - 1.5f) / 12.0f, 0.0f, 1.0f);
            const float alpha = 0.16f + t * 0.30f;
            Vec3f fused{
                up_.x * (1.0f - alpha) + u_acc.x * alpha,
                up_.y * (1.0f - alpha) + u_acc.y * alpha,
                up_.z * (1.0f - alpha) + u_acc.z * alpha,
            };
            normalize_in_place(fused);
            up_ = fused;
        }

        // Sync with R-key camera image rotation (180 = normal Cardputer Zero handheld upright;
        // 0 = rotated 180 deg around optical axis -> negate body X and Y).
        const float ux = (rotation_ == 0) ? -up_.x : up_.x;
        const float uy = (rotation_ == 0) ? -up_.y : up_.y;
        const float uz = up_.z;

        const float xy_norm = std::hypot(ux, uy);
        const float raw_pitch = std::atan2(-uz, xy_norm) * kImuRadToDeg;
        const float pitch = std::clamp(raw_pitch - pitch_offset_deg_, -90.0f, 90.0f);

        // Preserve stable roll near overhead pole; overhead bullseye takes over above 70 deg.
        float raw_roll = last_raw_roll_deg_;
        if (xy_norm > 0.05f) {
            raw_roll = wrap_deg(std::atan2(-ux, uy) * kImuRadToDeg - roll_offset_deg_);
            last_raw_roll_deg_ = raw_roll;
        }

        const float abs_z = std::max(0.05f, std::abs(uz));
        const float flat_x = std::clamp(std::atan2(-ux, abs_z) * kImuRadToDeg - roll_offset_deg_, -45.0f, 45.0f);
        const float flat_y = std::clamp(std::atan2(-uy, abs_z) * kImuRadToDeg - pitch_offset_deg_, -45.0f, 45.0f);

        // Overhead auto-switch with 5 deg hysteresis (enter > 70 deg, exit < 65 deg).
        const float abs_pitch = std::abs(pitch);
        if (!overhead_ && abs_pitch > kOverheadEnterDeg) {
            overhead_ = true;
            locked_ = false;
        } else if (overhead_ && abs_pitch < kOverheadExitDeg) {
            overhead_ = false;
            locked_ = false;
        }

        // Portrait auto-switch with 10 deg hysteresis around +-90 deg (enter [60, 120], exit outside [50, 130]).
        if (!overhead_ && xy_norm > 0.05f) {
            int next_portrait = portrait_;
            if (portrait_ == 1) {
                if (raw_roll < kPortraitExitMinDeg || raw_roll > kPortraitExitMaxDeg) {
                    next_portrait = 0;
                }
            } else if (portrait_ == -1) {
                if (raw_roll > -kPortraitExitMinDeg || raw_roll < -kPortraitExitMaxDeg) {
                    next_portrait = 0;
                }
            }
            if (next_portrait == 0) {
                if (raw_roll >= kPortraitEnterMinDeg && raw_roll <= kPortraitEnterMaxDeg) {
                    next_portrait = 1;
                } else if (raw_roll <= -kPortraitEnterMinDeg && raw_roll >= -kPortraitEnterMaxDeg) {
                    next_portrait = -1;
                }
            }
            if (next_portrait != portrait_) {
                portrait_ = next_portrait;
                locked_ = false;
            }
        }

        // Relative roll from active horizon reference (0 deg landscape, +90 deg portrait CW, -90 deg portrait CCW).
        const float roll = (portrait_ == 1)
                               ? wrap_deg(raw_roll - 90.0f)
                               : ((portrait_ == -1) ? wrap_deg(raw_roll + 90.0f) : raw_roll);

        // Level-lock hysteresis so green indicator never chatters on the threshold boundary.
        if (overhead_) {
            const float rad_err = std::hypot(flat_x, flat_y);
            if (!locked_ && rad_err <= kOverheadLockInDeg) locked_ = true;
            else if (locked_ && rad_err > kOverheadLockOutDeg) locked_ = false;
        } else {
            const float ar = std::abs(roll);
            const float ap = std::abs(pitch);
            if (!locked_ && ar <= kHorizonRollLockInDeg && ap <= kHorizonPitchLockInDeg) {
                locked_ = true;
            } else if (locked_ && (ar > kHorizonRollLockOutDeg || ap > kHorizonPitchLockOutDeg)) {
                locked_ = false;
            }
        }

        ImuPose out;
        out.valid = true;
        out.locked = locked_;
        out.overhead = overhead_;
        out.using_gyro = have_gyro;
        out.portrait = portrait_;
        out.roll_deg = roll;
        out.pitch_deg = pitch;
        out.flat_x_deg = flat_x;
        out.flat_y_deg = flat_y;
        out.raw_accel_ms2 = acc;
        out.raw_gyro_rads = gyro;
        last_pose_ = out;
        return out;
    }

private:
    static void normalize_in_place(Vec3f &v) noexcept {
        const float m = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
        if (m > 1e-6f && std::isfinite(m)) {
            v.x /= m;
            v.y /= m;
            v.z /= m;
        } else {
            v = {0.0f, 1.0f, 0.0f};
        }
    }

    static float wrap_deg(float d) noexcept {
        while (d > 180.0f) d -= 360.0f;
        while (d < -180.0f) d += 360.0f;
        return d;
    }

    ImuAxisMap axis_map_;
    int rotation_ = 180;
    float roll_offset_deg_ = 0.0f;
    float pitch_offset_deg_ = 0.0f;
    bool initialized_ = false;
    Vec3f up_{0.0f, 1.0f, 0.0f};
    Vec3f gyro_bias_{0.0f, 0.0f, 0.0f};
    bool overhead_ = false;
    bool locked_ = false;
    int portrait_ = 0;
    float last_raw_roll_deg_ = 0.0f;
    ImuPose last_pose_{};
};

namespace imu_detail {

inline std::string read_small_text_file(const std::filesystem::path &p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return {};
    std::string s;
    std::getline(in, s);
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) {
        s.pop_back();
    }
    return s;
}

inline std::optional<double> parse_sysfs_double(std::string_view text) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == '\r' || text.back() == '\n' || text.back() == ' ' || text.back() == '\t')) {
        text.remove_suffix(1);
    }
    if (text.empty() || text.size() >= 64) return std::nullopt;
    char buf[64];
    std::memcpy(buf, text.data(), text.size());
    buf[text.size()] = '\0';
    char *end = nullptr;
    double v = std::strtod(buf, &end);
    if (!end || end == buf || !std::isfinite(v)) return std::nullopt;
    return v;
}

inline std::optional<double> read_double_file(const std::filesystem::path &p) {
    return parse_sysfs_double(read_small_text_file(p));
}

inline std::string to_lower_copy(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

inline bool is_readable_file(const std::filesystem::path &p) {
    std::ifstream in(p, std::ios::binary);
    return static_cast<bool>(in);
}

#if !defined(_WIN32)
inline std::optional<double> pread_double_fd(int fd) noexcept {
    if (fd < 0) return std::nullopt;
    char buf[64];
    ssize_t n = ::pread(fd, buf, sizeof(buf) - 1, 0);
    if (n <= 0) return std::nullopt;
    buf[n] = '\0';
    return parse_sysfs_double(std::string_view(buf, static_cast<size_t>(n)));
}
#endif

}  // namespace imu_detail

// Probe Linux IIO sysfs for a BMI270 device (never hardcodes iio:device0).
// Also checks /dev/iio:device* when sysfs is missing so diagnostics report the exact state.
inline ImuDeviceInfo probe_bmi270_iio(const std::filesystem::path &sysfs_root = "/sys/bus/iio/devices",
                                      const std::filesystem::path &dev_root = "/dev") {
    namespace fs = std::filesystem;
    ImuDeviceInfo info;
    std::error_code ec;

    std::vector<fs::path> candidates;
    bool forced = false;
    if (sysfs_root == "/sys/bus/iio/devices") {
        if (const char *override_dir = std::getenv("FILMBOX_IMU_IIO_DIR"); override_dir && *override_dir) {
            candidates.emplace_back(override_dir);
            forced = true;
        }
    }
    if (!forced && fs::is_directory(sysfs_root, ec)) {
        for (const auto &entry : fs::directory_iterator(sysfs_root, ec)) {
            std::string fname = entry.path().filename().string();
#if defined(_WIN32)
            // Windows NTFS forbids ':' in directory names; allow iio_device* in Windows host tests.
            if (!fname.starts_with("iio:device") && !fname.starts_with("iio_device")) continue;
#else
            if (!fname.starts_with("iio:device")) continue;
#endif
            candidates.push_back(entry.path());
        }
        std::sort(candidates.begin(), candidates.end());
    }

    for (const auto &dir : candidates) {
        const std::string name = imu_detail::read_small_text_file(dir / "name");
        const std::string lower = imu_detail::to_lower_copy(name);
        if (!forced && lower.find("bmi270") == std::string::npos) {
            continue;
        }

        const fs::path ax = dir / "in_accel_x_raw";
        const fs::path ay = dir / "in_accel_y_raw";
        const fs::path az = dir / "in_accel_z_raw";
        const fs::path dev_cand = dev_root / dir.filename();
        if (fs::exists(dev_cand, ec)) {
            info.dev_node = dev_cand;
        }
        if (!imu_detail::is_readable_file(ax) ||
            !imu_detail::is_readable_file(ay) ||
            !imu_detail::is_readable_file(az)) {
            info.name = name;
            info.sysfs_dir = dir;
            info.note = "bmi270 found but in_accel_*_raw unreadable";
            continue;
        }

        info.available = true;
        info.name = name.empty() ? "bmi270" : name;
        info.sysfs_dir = dir;
        if (auto sc = imu_detail::read_double_file(dir / "in_accel_scale"); sc && *sc > 0.0) {
            info.accel_scale = *sc;
        } else {
            info.accel_scale = kBmi270DefaultAccelScale;
        }

        const fs::path gx = dir / "in_anglvel_x_raw";
        const fs::path gy = dir / "in_anglvel_y_raw";
        const fs::path gz = dir / "in_anglvel_z_raw";
        auto gsc = imu_detail::read_double_file(dir / "in_anglvel_scale");
        if (gsc && *gsc > 0.0 &&
            imu_detail::is_readable_file(gx) &&
            imu_detail::is_readable_file(gy) &&
            imu_detail::is_readable_file(gz)) {
            info.has_gyro = true;
            info.gyro_scale = *gsc;
        }
        info.note = info.has_gyro ? "iio-sysfs-6axis" : "iio-sysfs-3axis";
        return info;
    }

    // Sysfs unavailable or no matching BMI270 node: check /dev/iio:device* for diagnostics.
    if (info.note.empty()) {
        std::vector<fs::path> dev_iios;
        if (fs::is_directory(dev_root, ec)) {
            for (const auto &entry : fs::directory_iterator(dev_root, ec)) {
                std::string fname = entry.path().filename().string();
                if (fname.starts_with("iio:device")) {
                    dev_iios.push_back(entry.path());
                }
            }
            std::sort(dev_iios.begin(), dev_iios.end());
        }
        if (!dev_iios.empty()) {
            info.dev_node = dev_iios.front();
            info.note = "found " + dev_iios.front().string() + " without readable bmi270 sysfs";
        } else {
            info.note = "no bmi270 iio device";
        }
    }
    return info;
}

class ImuMonitor {
public:
    ImuMonitor() : fusion_(ImuAxisMap::from_env_or_default()) {}
    ~ImuMonitor() { stop(); }

    ImuMonitor(const ImuMonitor &) = delete;
    ImuMonitor &operator=(const ImuMonitor &) = delete;

    // Discover BMI270 IIO sysfs device once at startup. Does NOT spawn any thread.
    bool probe(const std::filesystem::path &sysfs_root = "/sys/bus/iio/devices",
               const std::filesystem::path &dev_root = "/dev") {
        stop();
        info_ = probe_bmi270_iio(sysfs_root, dev_root);
        return info_.available;
    }

    bool available() const noexcept { return info_.available; }
    const ImuDeviceInfo &info() const noexcept { return info_; }

    void set_rotation(int rotation) noexcept {
        std::lock_guard<std::mutex> lock(cfg_mu_);
        rotation_ = (rotation == 0) ? 0 : 180;
    }

    void set_offsets(float roll_off_deg, float pitch_off_deg) noexcept {
        std::lock_guard<std::mutex> lock(cfg_mu_);
        roll_offset_deg_ = std::clamp(roll_off_deg, -15.0f, 15.0f);
        pitch_offset_deg_ = std::clamp(pitch_off_deg, -15.0f, 15.0f);
    }

    // Spawn low-priority worker thread ONLY when an IMU was detected.
    void start() {
        if (!info_.available || worker_.joinable()) return;
        stop_flag_.store(false, std::memory_order_release);
        worker_ = std::thread([this]() { run_loop(); });
    }

    // Enable or suspend background polling (thread sleeps on condition_variable when inactive).
    void set_active(bool active) noexcept {
        if (!info_.available) return;
        const bool prev = active_.exchange(active, std::memory_order_acq_rel);
        if (prev != active) {
            std::lock_guard<std::mutex> lock(wake_mu_);
            wake_cv_.notify_one();
        }
    }

    // Cleanly wake & join background thread. Safe to call multiple times or if never started.
    void stop() noexcept {
        stop_flag_.store(true, std::memory_order_release);
        active_.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(wake_mu_);
            wake_cv_.notify_all();
        }
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    // Non-blocking snapshot for the 25 fps UI loop (<1 us).
    ImuPose snapshot() const noexcept {
        std::lock_guard<std::mutex> lock(pose_mu_);
        return pose_;
    }

    // Synchronous single-shot read for --diagnose (does not require start()).
    std::optional<ImuPose> sample_once() const {
        if (!info_.available) return std::nullopt;
        const auto ax = imu_detail::read_double_file(info_.sysfs_dir / "in_accel_x_raw");
        const auto ay = imu_detail::read_double_file(info_.sysfs_dir / "in_accel_y_raw");
        const auto az = imu_detail::read_double_file(info_.sysfs_dir / "in_accel_z_raw");
        if (!ax || !ay || !az) return std::nullopt;

        Vec3f acc{
            static_cast<float>(*ax * info_.accel_scale),
            static_cast<float>(*ay * info_.accel_scale),
            static_cast<float>(*az * info_.accel_scale),
        };
        Vec3f gyro{};
        const Vec3f *gyro_ptr = nullptr;
        if (info_.has_gyro) {
            const auto gx = imu_detail::read_double_file(info_.sysfs_dir / "in_anglvel_x_raw");
            const auto gy = imu_detail::read_double_file(info_.sysfs_dir / "in_anglvel_y_raw");
            const auto gz = imu_detail::read_double_file(info_.sysfs_dir / "in_anglvel_z_raw");
            if (gx && gy && gz) {
                gyro = {
                    static_cast<float>(*gx * info_.gyro_scale),
                    static_cast<float>(*gy * info_.gyro_scale),
                    static_cast<float>(*gz * info_.gyro_scale),
                };
                gyro_ptr = &gyro;
            }
        }
        ImuFusion tmp(ImuAxisMap::from_env_or_default());
        {
            std::lock_guard<std::mutex> lock(cfg_mu_);
            tmp.set_rotation(rotation_);
            tmp.set_offsets(roll_offset_deg_, pitch_offset_deg_);
        }
        return tmp.update(acc, gyro_ptr, 0.02f);
    }

private:
    void run_loop() {
        using namespace std::chrono;
#if !defined(_WIN32)
        // Lower polling thread priority so libcamera preview & audio always preempt IMU reads.
        (void)::setpriority(PRIO_PROCESS, 0, 10);
#endif

        auto open_ro = [](const std::filesystem::path &p) -> Fd {
#if !defined(_WIN32)
            return Fd(::open(p.c_str(), O_RDONLY | O_CLOEXEC));
#else
            (void)p;
            return Fd{};
#endif
        };

        auto read_channel = [](const Fd &fd, const std::filesystem::path &p) -> std::optional<double> {
#if !defined(_WIN32)
            if (fd) return imu_detail::pread_double_fd(fd.n);
#else
            (void)fd;
#endif
            return imu_detail::read_double_file(p);
        };

        const std::filesystem::path p_ax = info_.sysfs_dir / "in_accel_x_raw";
        const std::filesystem::path p_ay = info_.sysfs_dir / "in_accel_y_raw";
        const std::filesystem::path p_az = info_.sysfs_dir / "in_accel_z_raw";
        const std::filesystem::path p_gx = info_.sysfs_dir / "in_anglvel_x_raw";
        const std::filesystem::path p_gy = info_.sysfs_dir / "in_anglvel_y_raw";
        const std::filesystem::path p_gz = info_.sysfs_dir / "in_anglvel_z_raw";

        Fd fd_ax = open_ro(p_ax);
        Fd fd_ay = open_ro(p_ay);
        Fd fd_az = open_ro(p_az);
        Fd fd_gx = info_.has_gyro ? open_ro(p_gx) : Fd{};
        Fd fd_gy = info_.has_gyro ? open_ro(p_gy) : Fd{};
        Fd fd_gz = info_.has_gyro ? open_ro(p_gz) : Fd{};

        auto t_prev = steady_clock::now();
        bool was_active = false;
        int consec_fail = 0;

        while (!stop_flag_.load(std::memory_order_acquire)) {
            if (!active_.load(std::memory_order_acquire)) {
                was_active = false;
                std::unique_lock<std::mutex> lock(wake_mu_);
                wake_cv_.wait(lock, [this]() {
                    return stop_flag_.load(std::memory_order_acquire) ||
                           active_.load(std::memory_order_acquire);
                });
                continue;
            }

            const auto t_now = steady_clock::now();
            float dt = 0.02f;
            if (!was_active) {
                fusion_.reset();
                t_prev = t_now;
                was_active = true;
            } else {
                dt = duration<float>(t_now - t_prev).count();
                t_prev = t_now;
            }

            {
                std::lock_guard<std::mutex> lock(cfg_mu_);
                fusion_.set_rotation(rotation_);
                fusion_.set_offsets(roll_offset_deg_, pitch_offset_deg_);
            }

            const auto ax = read_channel(fd_ax, p_ax);
            const auto ay = read_channel(fd_ay, p_ay);
            const auto az = read_channel(fd_az, p_az);

            if (ax && ay && az) {
                consec_fail = 0;
                Vec3f acc{
                    static_cast<float>(*ax * info_.accel_scale),
                    static_cast<float>(*ay * info_.accel_scale),
                    static_cast<float>(*az * info_.accel_scale),
                };
                Vec3f gyro{};
                const Vec3f *gyro_ptr = nullptr;
                if (info_.has_gyro) {
                    const auto gx = read_channel(fd_gx, p_gx);
                    const auto gy = read_channel(fd_gy, p_gy);
                    const auto gz = read_channel(fd_gz, p_gz);
                    if (gx && gy && gz) {
                        gyro = {
                            static_cast<float>(*gx * info_.gyro_scale),
                            static_cast<float>(*gy * info_.gyro_scale),
                            static_cast<float>(*gz * info_.gyro_scale),
                        };
                        gyro_ptr = &gyro;
                    }
                }
                const ImuPose next_pose = fusion_.update(acc, gyro_ptr, dt);
                {
                    std::lock_guard<std::mutex> lock(pose_mu_);
                    pose_ = next_pose;
                }
            } else {
                ++consec_fail;
                if (consec_fail >= 25) {
                    std::lock_guard<std::mutex> lock(pose_mu_);
                    pose_.valid = false;
                }
                if (consec_fail >= 100) {
                    // Persistent I2C/IIO failure: exit worker cleanly so app never spins.
                    break;
                }
            }

            const auto sleep_dur = (consec_fail >= 25) ? milliseconds(200) : milliseconds(20);
            std::unique_lock<std::mutex> lock(wake_mu_);
            wake_cv_.wait_for(lock, sleep_dur, [this]() {
                return stop_flag_.load(std::memory_order_acquire) ||
                       !active_.load(std::memory_order_acquire);
            });
        }
    }

    ImuDeviceInfo info_{};
    ImuFusion fusion_;

    mutable std::mutex cfg_mu_;
    int rotation_ = 180;
    float roll_offset_deg_ = 0.0f;
    float pitch_offset_deg_ = 0.0f;

    mutable std::mutex pose_mu_;
    ImuPose pose_{};

    std::atomic<bool> stop_flag_{false};
    std::atomic<bool> active_{false};
    std::mutex wake_mu_;
    std::condition_variable wake_cv_;
    std::thread worker_;
};

}  // namespace fb
