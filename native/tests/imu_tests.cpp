// Portable C++20 unit tests for fb_imu.hpp (axis mapping, 6-axis & 3-axis fusion,
// R-key 0/180 rotation sync, |pitch|>70 overhead bullseye hysteresis, IIO sysfs discovery,
// and ImuMonitor thread lifecycle).

#include "fb_imu.hpp"

#include <cassert>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>

namespace fs = std::filesystem;

static void write_text(const fs::path &p, const std::string &txt) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    assert(out.good());
    out << txt;
}

static void test_axis_map_parse() {
    auto m0 = fb::ImuAxisMap::parse("+x,+y,+z");
    assert(m0.has_value());
    auto v0 = m0->apply({1.0f, 2.0f, 3.0f});
    assert(std::abs(v0.x - 1.0f) < 1e-5f && std::abs(v0.y - 2.0f) < 1e-5f && std::abs(v0.z - 3.0f) < 1e-5f);

    auto m1 = fb::ImuAxisMap::parse("-y, +x, -z");
    assert(m1.has_value());
    auto v1 = m1->apply({1.0f, 2.0f, 3.0f});
    assert(std::abs(v1.x - (-2.0f)) < 1e-5f && std::abs(v1.y - 1.0f) < 1e-5f && std::abs(v1.z - (-3.0f)) < 1e-5f);

    // Default Cardputer Zero axis map must match "+y,-x,+z" (official Compass mapBmi270ToScreen)
    auto m_cpz = fb::ImuAxisMap::default_cardputer_zero();
    auto v_cpz = m_cpz.apply({-fb::kImuGravity, 0.0f, 0.0f});
    assert(std::abs(v_cpz.x) < 1e-5f && std::abs(v_cpz.y - fb::kImuGravity) < 1e-5f && std::abs(v_cpz.z) < 1e-5f);

    // Invalid specs rejected cleanly
    assert(!fb::ImuAxisMap::parse("").has_value());
    assert(!fb::ImuAxisMap::parse("x,x,z").has_value());
    assert(!fb::ImuAxisMap::parse("x,y").has_value());
    assert(!fb::ImuAxisMap::parse("x,y,w").has_value());
}

static void test_fusion_horizon_and_rotation() {
    fb::ImuFusion f;
    f.set_rotation(180);  // Normal upright Cardputer Zero camera orientation

    // Helper: convert body (+Right, +Up, +OutOfScreen) -> raw Cardputer Zero BMI270 (+y,-x,+z inverse: raw = (-by, +bx, +bz))
    auto body_to_raw = [](float bx, float by, float bz) -> fb::Vec3f {
        return {-by, bx, bz};
    };

    // 1. Level upright on Cardputer Zero: sensor +X points down -> raw accel = (-g, 0, 0)
    fb::Vec3f g_zero{0.0f, 0.0f, 0.0f};
    auto p = f.update(body_to_raw(0.0f, fb::kImuGravity, 0.0f), &g_zero, 0.02f);
    assert(p.valid && p.using_gyro);
    assert(!p.overhead);
    assert(p.locked);
    assert(std::abs(p.roll_deg) < 0.05f);
    assert(std::abs(p.pitch_deg) < 0.05f);

    // 2. Tilted roll=+7 deg (right side dipped -> body bx < 0 -> raw.y < 0),
    //    pitch=+5 deg (lens tilted up -> body bz < 0 -> raw.z < 0)
    f.reset();
    const float r_rad = 7.0f * fb::kImuDegToRad;
    const float p_rad = 5.0f * fb::kImuDegToRad;
    const float xy = fb::kImuGravity * std::cos(p_rad);
    fb::Vec3f acc_tilt = body_to_raw(
        -xy * std::sin(r_rad),
        xy * std::cos(r_rad),
        -fb::kImuGravity * std::sin(p_rad));
    p = f.update(acc_tilt, &g_zero, 0.02f);
    assert(p.valid && !p.overhead && !p.locked);
    assert(std::abs(p.roll_deg - 7.0f) < 0.1f);
    assert(std::abs(p.pitch_deg - 5.0f) < 0.1f);

    // 3. Calibration offsets cancel tilt back into locked level
    f.set_offsets(7.0f, 5.0f);
    p = f.update(acc_tilt, &g_zero, 0.02f);
    assert(p.locked);
    assert(std::abs(p.roll_deg) < 0.1f);
    assert(std::abs(p.pitch_deg) < 0.1f);
    f.set_offsets(0.0f, 0.0f);

    // 4. R-key rotation=0 (upside-down camera: raw accel = (+g, 0, 0) should read 0 deg level!)
    f.reset();
    f.set_rotation(0);
    p = f.update(body_to_raw(0.0f, -fb::kImuGravity, 0.0f), &g_zero, 0.02f);
    assert(p.valid && !p.overhead && p.locked);
    assert(std::abs(p.roll_deg) < 0.1f);
    assert(std::abs(p.pitch_deg) < 0.1f);
}

static void test_fusion_gyro_and_overhead_hysteresis() {
    fb::ImuFusion f;
    f.set_rotation(180);

    auto body_to_raw = [](float bx, float by, float bz) -> fb::Vec3f {
        return {-by, bx, bz};
    };

    // Start level upright: raw accel = (-g, 0, 0)
    fb::Vec3f g0{0.0f, 0.0f, 0.0f};
    auto p = f.update(body_to_raw(0.0f, fb::kImuGravity, 0.0f), &g0, 0.02f);
    assert(p.locked);

    // Inject clockwise roll angular velocity around optical axis (-Z) -> roll increases immediately
    fb::Vec3f g_roll = body_to_raw(0.0f, 0.0f, -1.0f);  // raw (0, 0, -1) => +57.3 deg/s roll
    for (int i = 0; i < 6; ++i) {
        p = f.update(body_to_raw(0.0f, fb::kImuGravity, 0.0f), &g_roll, 0.02f);
    }
    assert(p.roll_deg > 4.0f);
    assert(!p.locked);

    // Inject lens-up pitch angular velocity around body +Right (raw +Y = +1 rad/s) -> pitch increases immediately
    f.reset();
    p = f.update(body_to_raw(0.0f, fb::kImuGravity, 0.0f), &g0, 0.02f);
    fb::Vec3f g_pitch = body_to_raw(1.0f, 0.0f, 0.0f);  // raw (0, +1, 0) => +57.3 deg/s pitch up
    for (int i = 0; i < 6; ++i) {
        p = f.update(body_to_raw(0.0f, fb::kImuGravity, 0.0f), &g_pitch, 0.02f);
    }
    assert(p.pitch_deg > 4.0f);
    assert(!p.locked);

    // Test 3-axis accelerometer-only fallback (nullptr gyro)
    f.reset();
    p = f.update(body_to_raw(0.0f, fb::kImuGravity, 0.0f), nullptr, 0.02f);
    assert(p.valid && !p.using_gyro && p.locked);

    // Overhead mode hysteresis: enter > 70 deg, hold between 65..70 deg, exit < 65 deg
    auto make_pitch_acc = [&](float pitch_deg, float roll_deg = 0.0f) -> fb::Vec3f {
        const float pr = pitch_deg * fb::kImuDegToRad;
        const float rr = roll_deg * fb::kImuDegToRad;
        const float xy = fb::kImuGravity * std::cos(pr);
        return body_to_raw(-xy * std::sin(rr), xy * std::cos(rr), -fb::kImuGravity * std::sin(pr));
    };

    f.reset();
    p = f.update(make_pitch_acc(-68.0f), nullptr, 0.02f);
    assert(!p.overhead);

    // Drive steadily past -72 deg -> enters overhead bullseye mode
    for (int i = 0; i < 40; ++i) {
        p = f.update(make_pitch_acc(-73.0f), nullptr, 0.02f);
    }
    assert(p.overhead);

    // Pull back to -68 deg -> stays in overhead mode thanks to 5-deg hysteresis
    for (int i = 0; i < 40; ++i) {
        p = f.update(make_pitch_acc(-68.0f), nullptr, 0.02f);
    }
    assert(p.overhead);

    // Pull back to -62 deg -> exits overhead back to Scheme E horizon
    for (int i = 0; i < 40; ++i) {
        p = f.update(make_pitch_acc(-62.0f), nullptr, 0.02f);
    }
    assert(!p.overhead);

    // Straight-down flatlay: screen facing up -> raw = (0, 0, +g) => overhead locked green!
    f.reset();
    p = f.update({0.0f, 0.0f, fb::kImuGravity}, nullptr, 0.02f);
    assert(p.overhead && p.locked);
    assert(std::abs(p.flat_x_deg) < 0.1f && std::abs(p.flat_y_deg) < 0.1f);
}

static void test_fusion_portrait_switching() {
    fb::ImuFusion f;
    f.set_rotation(180);
    fb::Vec3f g0{0.0f, 0.0f, 0.0f};

    auto body_to_raw = [](float bx, float by, float bz) -> fb::Vec3f {
        return {-by, bx, bz};
    };
    auto make_acc = [&](float raw_roll_deg, float pitch_deg = 0.0f) -> fb::Vec3f {
        const float rr = raw_roll_deg * fb::kImuDegToRad;
        const float pr = pitch_deg * fb::kImuDegToRad;
        const float xy = fb::kImuGravity * std::cos(pr);
        return body_to_raw(-xy * std::sin(rr), xy * std::cos(rr), -fb::kImuGravity * std::sin(pr));
    };

    // 1. Cold start in Portrait CW (+90 deg: left edge up -> body (-g, 0, 0) -> raw (0, -g, 0))
    auto p = f.update(make_acc(90.0f, 0.0f), &g0, 0.02f);
    assert(p.valid && !p.overhead && p.portrait == 1 && p.locked);
    assert(std::abs(p.roll_deg) < 0.05f && std::abs(p.pitch_deg) < 0.05f);

    // 2. Cold start in Portrait CCW (-90 deg: right edge up -> body (+g, 0, 0) -> raw (0, +g, 0))
    f.reset();
    p = f.update(make_acc(-90.0f, 0.0f), &g0, 0.02f);
    assert(p.valid && !p.overhead && p.portrait == -1 && p.locked);
    assert(std::abs(p.roll_deg) < 0.05f && std::abs(p.pitch_deg) < 0.05f);

    // 3. Relative roll & pitch in Portrait CW (+97 deg raw -> +7 deg CW relative, +5 deg pitch)
    f.reset();
    p = f.update(make_acc(97.0f, 5.0f), &g0, 0.02f);
    assert(p.portrait == 1 && !p.locked);
    assert(std::abs(p.roll_deg - 7.0f) < 0.1f && std::abs(p.pitch_deg - 5.0f) < 0.1f);

    // Calibration offsets cancel tilt back to green lock in portrait too
    f.set_offsets(7.0f, 5.0f);
    p = f.update(make_acc(97.0f, 5.0f), &g0, 0.02f);
    assert(p.portrait == 1 && p.locked);
    assert(std::abs(p.roll_deg) < 0.1f && std::abs(p.pitch_deg) < 0.1f);
    f.set_offsets(0.0f, 0.0f);

    // 4. Relative roll & pitch in Portrait CCW (-83 deg raw -> +7 deg CW relative, -5 deg pitch)
    f.reset();
    p = f.update(make_acc(-83.0f, -5.0f), &g0, 0.02f);
    assert(p.portrait == -1 && !p.locked);
    assert(std::abs(p.roll_deg - 7.0f) < 0.1f && std::abs(p.pitch_deg - (-5.0f)) < 0.1f);

    // 5. Hysteresis sweep: Landscape <-> Portrait CW and Portrait CCW (enter 60..120, exit <50 or >130)
    f.reset();
    p = f.update(make_acc(0.0f), nullptr, 0.02f);
    assert(p.portrait == 0 && p.locked);

    auto settle = [&](float raw_roll_deg, float pitch_deg = 0.0f) -> fb::ImuPose {
        fb::ImuPose out{};
        for (int i = 0; i < 45; ++i) {
            out = f.update(make_acc(raw_roll_deg, pitch_deg), nullptr, 0.02f);
        }
        return out;
    };

    p = settle(55.0f);
    assert(p.portrait == 0);                      // Still landscape below 60 deg
    p = settle(65.0f);
    assert(p.portrait == 1);                      // Switched to Portrait CW
    assert(std::abs(p.roll_deg - (-25.0f)) < 0.5f);
    p = settle(55.0f);
    assert(p.portrait == 1);                      // Held in Portrait CW inside [50, 60] hysteresis band
    p = settle(45.0f);
    assert(p.portrait == 0);                      // Exited back to landscape below 50 deg

    // Upside-down (+180 deg) without R-key exits portrait and does NOT falsely lock green
    p = settle(90.0f);
    assert(p.portrait == 1 && p.locked);
    p = settle(135.0f);
    assert(p.portrait == 0 && !p.locked);
    p = settle(180.0f);
    assert(p.portrait == 0 && !p.locked);
    assert(std::abs(p.roll_deg) > 170.0f);

    // Negative side hysteresis (Portrait CCW)
    f.reset();
    p = settle(-55.0f);
    assert(p.portrait == 0);
    p = settle(-65.0f);
    assert(p.portrait == -1);
    assert(std::abs(p.roll_deg - 25.0f) < 0.5f);
    p = settle(-55.0f);
    assert(p.portrait == -1);
    p = settle(-45.0f);
    assert(p.portrait == 0);

    // 6. R-key 180 deg flip in Portrait CW instantaneously flips to Portrait CCW and stays locked
    f.reset();
    f.set_rotation(180);
    const fb::Vec3f acc_cw = make_acc(90.0f, 0.0f);
    p = f.update(acc_cw, &g0, 0.02f);
    assert(p.portrait == 1 && p.locked);
    f.set_rotation(0);
    p = f.update(acc_cw, &g0, 0.02f);
    assert(p.portrait == -1 && p.locked && std::abs(p.roll_deg) < 0.1f);
    f.set_rotation(180);

    // 7. Portrait CW -> Overhead flatlay -> Exit back to Landscape cleanly
    f.reset();
    p = f.update(make_acc(90.0f, 0.0f), nullptr, 0.02f);
    assert(p.portrait == 1 && !p.overhead);
    p = settle(90.0f, -75.0f);
    assert(p.overhead);
    p = settle(0.0f, -50.0f);
    assert(!p.overhead && p.portrait == 0);
}

static void test_iio_probe_and_monitor_lifecycle() {
    fs::path tmp_root = fs::temp_directory_path() / "fb_native_imu_test";
    std::error_code ec;
    fs::remove_all(tmp_root, ec);

    // 1. Missing directory -> graceful unavailable, start/stop never crash or spawn
    {
        fb::ImuMonitor mon;
        assert(!mon.probe(tmp_root / "does_not_exist", tmp_root / "no_dev"));
        assert(!mon.available());
        mon.start();
        mon.set_active(true);
        assert(!mon.snapshot().valid);
        mon.stop();
    }

    // 2. Synthetic sysfs with bmm150 on device0 and bmi270 on device1 -> selects device1!
#if defined(_WIN32)
    // NTFS forbids ':' in directory names; fb_imu.hpp accepts iio_device* for Windows host tests.
    const std::string dev0_name = "iio_device0";
    const std::string dev1_name = "iio_device1";
#else
    const std::string dev0_name = "iio:device0";
    const std::string dev1_name = "iio:device1";
#endif
    fs::path sysfs = tmp_root / "iio";
    fs::path devs = tmp_root / "dev";
    write_text(sysfs / dev0_name / "name", "bmm150\n");

    fs::path bmi = sysfs / dev1_name;
    write_text(bmi / "name", "bmi270\n");
    write_text(bmi / "in_accel_scale", "0.00059855\n");  // ~9.80665 / 16384
    write_text(bmi / "in_accel_x_raw", "-16384\n");      // Cardputer Zero upright: sensor +X points down
    write_text(bmi / "in_accel_y_raw", "0\n");
    write_text(bmi / "in_accel_z_raw", "0\n");
    write_text(bmi / "in_anglvel_scale", "0.001065\n");
    write_text(bmi / "in_anglvel_x_raw", "0\n");
    write_text(bmi / "in_anglvel_y_raw", "0\n");
    write_text(bmi / "in_anglvel_z_raw", "0\n");
    write_text(devs / dev1_name, "");

    auto info = fb::probe_bmi270_iio(sysfs, devs);
    assert(info.available);
    assert(info.has_gyro);
    assert(info.name == "bmi270");
    assert(info.sysfs_dir.filename() == dev1_name);
    assert(info.dev_node.filename() == dev1_name);

    // 3. Background thread starts, wakes on set_active(true), updates pose, sleeps, and joins cleanly
    fb::ImuMonitor mon;
    assert(mon.probe(sysfs, devs));
    auto once = mon.sample_once();
    assert(once.has_value() && once->valid && once->locked);

    mon.start();
    mon.set_active(true);
    fb::ImuPose got{};
    for (int i = 0; i < 40; ++i) {
        got = mon.snapshot();
        if (got.valid) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    assert(got.valid);
    assert(got.using_gyro);
    assert(got.locked);
    assert(!got.overhead);

    mon.set_active(false);
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    mon.stop();

    fs::remove_all(tmp_root, ec);
}

int main() {
    test_axis_map_parse();
    test_fusion_horizon_and_rotation();
    test_fusion_gyro_and_overhead_hysteresis();
    test_fusion_portrait_switching();
    test_iio_probe_and_monitor_lifecycle();
    std::cout << "imu_tests PASSED\n";
    return 0;
}
