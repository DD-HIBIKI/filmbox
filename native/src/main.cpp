// FilmBox Native — Phase 3 Features (MIT, built on CyberCam v0.8.1 chassis).
// Preserves FilmBox's non-negotiables:
//   1. 25fps live viewfinder at 1640x1232 2x2 binned sensor -> 320x170 RGB565 (with live LUT + sky fix)
//   2. Pause-without-teardown 8MP full-resolution capture + libturbojpeg atomic save (no 2MP downgrade)
//   3. Full 3D LUT (.cube) + single-pass halation + grain + sky-only colour fix on 4-core NEON CPU & VC4 EGLImage/PBO GPU
//   4. Native RGB565 Gallery, pure C++ QR + token-protected Wi-Fi HTTP share, H.264+AAC video, and timelapse MP4 export
//   5. Full ~/.config/filmbox/settings.json, ~/Pictures/FilmBox/, .cube LUT, camera.log compat

#include "fb_audio.hpp"
#include "fb_camera.hpp"
#include "fb_canvas.hpp"
#include "fb_date_stamp.hpp"
#include "fb_debounce.hpp"
#include "fb_display.hpp"
#include "fb_film.hpp"
#include "fb_gallery.hpp"
#include "fb_geometry.hpp"
#include "fb_hdr.hpp"
#include "fb_imu.hpp"
#include "fb_jpeg.hpp"
#include "fb_log.hpp"
#include "fb_lut.hpp"
#include "fb_settings.hpp"
#include "fb_ui.hpp"
#include "fb_video.hpp"
#include "fb_wifi_share.hpp"

#include <fcntl.h>
#include <linux/input.h>
#include <malloc.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono;
namespace fs = std::filesystem;

constexpr const char *kVersion = "1.0.1";

volatile std::sig_atomic_t g_quit = 0;

void on_signal(int) {
    g_quit = 1;
}

double ms_since(steady_clock::time_point t0) {
    return duration<double, std::milli>(steady_clock::now() - t0).count();
}

fs::path executable_dir() {
    std::error_code ec;
    fs::path exe = fs::read_symlink("/proc/self/exe", ec);
    return ec ? fs::current_path(ec) : exe.parent_path();
}

// Fast aspect-preserving downsample of a full-res still (e.g. 8MP -> 240x180, <2 ms)
// for instant Quick Review & 35mm film-advance slide without extra memory pressure.
void downsample_still_preview(const fb::RgbImage &src,
                              uint32_t max_w,
                              uint32_t max_h,
                              std::vector<uint8_t> &dst,
                              uint32_t &out_w,
                              uint32_t &out_h) {
    out_w = 0;
    out_h = 0;
    dst.clear();
    if (src.empty() || max_w == 0 || max_h == 0) return;

    uint32_t dw = max_w;
    uint32_t dh = max_h;
    if (static_cast<uint64_t>(src.w) * max_h > static_cast<uint64_t>(src.h) * max_w) {
        dh = std::max<uint32_t>(1u, static_cast<uint32_t>(static_cast<uint64_t>(max_w) * src.h / src.w));
    } else {
        dw = std::max<uint32_t>(1u, static_cast<uint32_t>(static_cast<uint64_t>(max_h) * src.w / src.h));
    }
    dst.resize(static_cast<size_t>(dw) * dh * 3u);
    for (uint32_t y = 0; y < dh; ++y) {
        const uint32_t sy = static_cast<uint32_t>(static_cast<uint64_t>(y) * src.h / dh);
        const uint8_t *srow = src.pixels.data() + static_cast<size_t>(sy) * src.w * 3u;
        uint8_t *drow = dst.data() + static_cast<size_t>(y) * dw * 3u;
        for (uint32_t x = 0; x < dw; ++x) {
            const uint32_t sx = static_cast<uint32_t>(static_cast<uint64_t>(x) * src.w / dw);
            const uint8_t *sp = srow + static_cast<size_t>(sx) * 3u;
            uint8_t *dp = drow + static_cast<size_t>(x) * 3u;
            dp[0] = sp[0];
            dp[1] = sp[1];
            dp[2] = sp[2];
        }
    }
    out_w = dw;
    out_h = dh;
}

struct Options {
    bool headless = false;
    bool diagnose = false;
    bool gallery_bench = false;
    unsigned seconds = 0;
    unsigned shots = 0;
    unsigned record_seconds = 0;
    unsigned lapse_seconds = 0;
    int lapse_interval_ms = 0;
    unsigned serve_test_seconds = 0;
    uint16_t wifi_port = 8765;
    int ae_budget_ms = 260;
    std::string fb_path = "/dev/fb0";
    std::string key_path;
    std::string settings_path;
    std::string output_dir;
    std::string luts_dir;
    std::string log_path;
    std::string audio_device;
    std::optional<int> override_res;
    std::optional<int> override_video;
    std::optional<int> override_fps;
    std::optional<double> override_zoom;
    std::optional<int> override_rot;
    std::optional<std::string> override_filter;
    std::optional<std::string> override_render;
    std::optional<int> override_colour_fix;
    std::optional<double> override_ev;
    std::optional<int> override_wb;
    std::optional<bool> override_hdr;
};

void print_help() {
    std::cout
        << "FilmBox Native " << kVersion << " (Phase 3 Features)\n"
        << "Usage: filmbox-native [options]\n"
        << "  --headless              Run without /dev/fb0 or evdev keyboard\n"
        << "  --seconds N             Run live preview for N seconds then exit\n"
        << "  --shots N               Take N automatic full-res photos (spaced 1.2s)\n"
        << "  --record-seconds N      Record H.264+AAC video for N seconds then resume preview & exit\n"
        << "  --video-preset NAME     Override video preset: 960P | 1080P | 720P | 480P\n"
        << "  --audio-device DEV      Override ALSA capture device (or 'none')\n"
        << "  --lapse-seconds N       Run timelapse for N seconds, export MP4, then exit\n"
        << "  --lapse-interval-ms M   Timelapse interval in ms (default from settings)\n"
        << "  --serve-test-seconds N  Run Wi-Fi QR HTTP server for N seconds (prints WIFI_URL)\n"
        << "  --wifi-port PORT        Wi-Fi HTTP server port (default 8765, 0=ephemeral)\n"
        << "  --gallery-bench         Scan media library & benchmark turbojpeg decode then exit\n"
        << "  --ae-budget-ms N        Bounded still AE settle budget in ms (default 260)\n"
        << "  --fb PATH               Framebuffer device (default /dev/fb0)\n"
        << "  --keyboard PATH         Keyboard evdev/FIFO path\n"
        << "  --settings PATH         settings.json path (default ~/.config/filmbox/settings.json)\n"
        << "  --output DIR            Media root directory (default ~/Pictures/FilmBox)\n"
        << "  --log PATH              camera.log path (default ~/.local/state/filmbox/camera.log)\n"
        << "  --resolution NAME       Override preset: 8MP | 1080P | 2MP | VGA\n"
        << "  --filter NAME           Override filter: NORMAL | LUT:<stem> | ...\n"
        << "  --render MODE           Override LUT render engine: auto | gpu | cpu\n"
        << "  --colour-fix 0..3       Override sky-only colour fix (0=OFF 1=LOW 2=MED 3=HIGH)\n"
        << "  --ev F                  Override exposure compensation (-2.0..+2.0)\n"
        << "  --wb 0..5               Override WB mode (0=AUTO 1=DAY 2=CLD 3=TNG 4=FLR 5=IND)\n"
        << "  --hdr 0|1               Override ISO 21496-1 Ultra HDR Gain Map JPEG\n"
        << "  --fps N                 Override preview FPS: 12|15|20|24|25|30\n"
        << "  --zoom F                Override zoom: 1 | 1.5 | 2 | 3\n"
        << "  --rotation 0|180        Override rotation\n"
        << "  --diagnose              Print detected settings, LUTs, audio, config paths and exit\n"
        << "  --help                  Show this message\n";
}

Options parse_options(int argc, char **argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto need = [&]() -> std::string {
            if (++i >= argc) throw std::runtime_error("missing value for " + a);
            return argv[i];
        };
        auto need_uint = [&]() -> unsigned {
            std::string s = need();
            size_t pos = 0;
            unsigned long v = std::stoul(s, &pos);
            if (pos != s.size() || v > 86400) throw std::runtime_error("invalid number for " + a);
            return static_cast<unsigned>(v);
        };
        if (a == "ui") continue;  // FilmBox 0.9.x APPLaunch compat: `filmbox ui`
        else if (a == "diagnose") o.diagnose = true;
        else if (a == "--headless") o.headless = true;
        else if (a == "--diagnose") o.diagnose = true;
        else if (a == "--gallery-bench") o.gallery_bench = true;
        else if (a == "--seconds") o.seconds = need_uint();
        else if (a == "--shots") {
            o.shots = need_uint();
            if (o.shots > 50) throw std::runtime_error("--shots max is 50");
        } else if (a == "--record-seconds") {
            o.record_seconds = need_uint();
            if (o.record_seconds > 3600) throw std::runtime_error("--record-seconds max is 3600");
        } else if (a == "--lapse-seconds") {
            o.lapse_seconds = need_uint();
            if (o.lapse_seconds > 3600) throw std::runtime_error("--lapse-seconds max is 3600");
        } else if (a == "--lapse-interval-ms") {
            o.lapse_interval_ms = static_cast<int>(need_uint());
            if (o.lapse_interval_ms < 200) throw std::runtime_error("--lapse-interval-ms min is 200");
        } else if (a == "--serve-test-seconds") {
            o.serve_test_seconds = need_uint();
        } else if (a == "--wifi-port") {
            unsigned p = need_uint();
            if (p > 65535) throw std::runtime_error("--wifi-port max is 65535");
            o.wifi_port = static_cast<uint16_t>(p);
        } else if (a == "--ae-budget-ms") {
            o.ae_budget_ms = static_cast<int>(need_uint());
            if (o.ae_budget_ms > 2000) throw std::runtime_error("--ae-budget-ms max is 2000");
        } else if (a == "--fb") o.fb_path = need();
        else if (a == "--keyboard") o.key_path = need();
        else if (a == "--settings") o.settings_path = need();
        else if (a == "--output") o.output_dir = need();
        else if (a == "--luts-dir") o.luts_dir = need();
        else if (a == "--log") o.log_path = need();
        else if (a == "--audio-device") o.audio_device = need();
        else if (a == "--resolution") {
            std::string v = need();
            for (char &c : v) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            int found = -1;
            for (size_t k = 0; k < fb::kResolutions.size(); ++k) {
                if (v == fb::kResolutions[k].label) {
                    found = static_cast<int>(k);
                    break;
                }
            }
            if (found < 0) throw std::runtime_error("invalid --resolution: " + v);
            o.override_res = found;
        } else if (a == "--video-preset") {
            std::string v = need();
            for (char &c : v) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            int found = -1;
            if (v == "960P") found = 0;
            else if (v == "1080P") found = 1;
            else if (v == "720P") found = 2;
            else if (v == "480P") found = 3;
            else {
                for (size_t k = 0; k < fb::kVideos.size(); ++k) {
                    if (v == fb::kVideos[k].label) { found = static_cast<int>(k); break; }
                }
            }
            if (found < 0) throw std::runtime_error("invalid --video-preset: " + v);
            o.override_video = found;
        } else if (a == "--fps") {
            int f = static_cast<int>(need_uint());
            if (f < 5 || f > 60) throw std::runtime_error("--fps must be 5..60");
            o.override_fps = f;
        } else if (a == "--zoom") {
            double z = std::stod(need());
            if (z < 1.0 || z > 3.0) throw std::runtime_error("--zoom must be 1..3");
            o.override_zoom = z;
        } else if (a == "--rotation") {
            int r = static_cast<int>(need_uint());
            if (r != 0 && r != 180) throw std::runtime_error("--rotation must be 0 or 180");
            o.override_rot = r;
        } else if (a == "--filter") {
            o.override_filter = need();
        } else if (a == "--render") {
            std::string r = need();
            for (char &c : r) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (r != "auto" && r != "gpu" && r != "cpu") {
                throw std::runtime_error("--render must be auto, gpu, or cpu");
            }
            o.override_render = r;
        } else if (a == "--colour-fix") {
            int cf = static_cast<int>(need_uint());
            if (cf < 0 || cf > 3) throw std::runtime_error("--colour-fix must be 0..3");
            o.override_colour_fix = cf;
        } else if (a == "--ev") {
            double ev = std::stod(need());
            if (ev < -2.0 || ev > 2.0) throw std::runtime_error("--ev must be -2.0..2.0");
            o.override_ev = ev;
        } else if (a == "--wb") {
            int wb = static_cast<int>(need_uint());
            if (wb < 0 || wb >= static_cast<int>(fb::kWbModeNames.size())) {
                throw std::runtime_error("--wb must be 0..5");
            }
            o.override_wb = wb;
        } else if (a == "--hdr") {
            unsigned h = need_uint();
            if (h > 1u) throw std::runtime_error("--hdr must be 0 or 1");
            o.override_hdr = (h == 1u);
        } else if (a == "--help" || a == "-h") {
            print_help();
            std::exit(0);
        } else {
            throw std::runtime_error("unknown option: " + a);
        }
    }
    return o;
}

enum class Overlay {
    None = 0,
    Help = 1,
    LookPicker = 2,
    ModeMenu = 3,
    Gallery = 4,
    WifiShare = 5,
    SettingsMenu = 6,
    LiveView,
    PairViewfinder,
};

}  // namespace

int main(int argc, char **argv) {
#if defined(__GLIBC__)
    // Keep multi-megabyte JPEG and HDR buffers out of per-thread arenas.
    // glibc's adaptive mmap threshold otherwise rises after full-frame frees
    // and short-lived encoder threads can retain several MiB per shot.
    ::mallopt(M_MMAP_THRESHOLD, 1024 * 1024);
#endif
    std::cout.setf(std::ios::unitbuf);
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    std::signal(SIGPIPE, SIG_IGN);

    try {
        const auto t_launch = steady_clock::now();
        const Options opt = parse_options(argc, argv);
        const fs::path exe_dir = executable_dir();

        if (!opt.log_path.empty()) {
            fb::Logger::instance().set_path(opt.log_path);
        }

        const fs::path settings_path = opt.settings_path.empty()
                                           ? fb::default_config_path()
                                           : fs::path(opt.settings_path);
        const fs::path media_root = opt.output_dir.empty()
                                        ? fb::default_media_root()
                                        : fs::path(opt.output_dir);

        // Quick non-camera utility modes (--gallery-bench, --serve-test-seconds)
        if (opt.gallery_bench) {
            const auto t0 = steady_clock::now();
            auto entries = fb::scan_media_library(media_root);
            double scan_ms = ms_since(t0);
            size_t decoded = 0;
            double total_dec_ms = 0.0;
            uint32_t last_ow = 0, last_oh = 0, last_dw = 0, last_dh = 0;
            for (const auto &e : entries) {
                if (e.kind != fb::MediaKind::Photo) continue;
                std::vector<uint8_t> rgb;
                uint32_t dw = 0, dh = 0, ow = 0, oh = 0;
                auto td = steady_clock::now();
                if (fb::decode_jpeg_scaled_rgb(e.path, 320, 122, rgb, dw, dh, &ow, &oh)) {
                    total_dec_ms += ms_since(td);
                    ++decoded;
                    last_ow = ow; last_oh = oh; last_dw = dw; last_dh = dh;
                    if (decoded >= 5) break;
                }
            }
            double avg_ms = decoded ? (total_dec_ms / static_cast<double>(decoded)) : 0.0;
            std::ostringstream gs;
            gs << "entries=" << entries.size()
               << " scan_ms=" << std::fixed << std::setprecision(1) << scan_ms
               << " decoded=" << decoded
               << " avg_decode_ms=" << avg_ms
               << " last_orig=" << last_ow << "x" << last_oh
               << " last_scaled=" << last_dw << "x" << last_dh
               << " " << fb::proc_mem_str();
            fb::log_event("GALLERY", gs.str());
            std::cout << "GALLERY_OK " << gs.str() << "\n";
            return 0;
        }

        if (opt.serve_test_seconds > 0) {
            fb::WifiShareServer srv(media_root, opt.wifi_port, opt.luts_dir);
            std::string err;
            if (!srv.start(&err)) {
                std::cerr << "WIFI_ERR " << err << "\n";
                return 1;
            }
            std::cout << "WIFI_URL " << srv.url() << "\n";
            std::cout << "WIFI_TOKEN " << srv.token() << "\n";
            std::cout << "WIFI_PORT " << srv.port() << "\n";
            std::cout << "WIFI_QR ver=" << srv.qr().version << " size=" << srv.qr().size << "\n";
            const auto t_end = steady_clock::now() + seconds(opt.serve_test_seconds);
            while (!g_quit && steady_clock::now() < t_end) {
                std::this_thread::sleep_for(milliseconds(50));
            }
            srv.stop();
            std::cout << "WIFI_STOPPED peak_rss_mb=" << fb::proc_peak_rss_mb() << "\n";
            return 0;
        }

        // 1. Paint boot splash to LCD immediately (<50 ms) before libcamera init (AGENTS.md §3.4),
        //    and reversibly suspend desktop/panel helpers so their clock never flashes over /dev/fb0.
        fb::DesktopGuard desktop_guard;
        std::vector<pid_t> held_helpers;
        std::unique_ptr<fb::Display> display;
        if (!opt.headless && !opt.diagnose) {
            held_helpers = desktop_guard.suspend_helpers();
            display = std::make_unique<fb::Display>(opt.fb_path);
        }
        fb::Canvas canvas(display ? display->width() : fb::kPreviewW,
                          display ? display->height() : fb::kPreviewH);
        if (display) {
            fb::draw_boot_screen(canvas, "STARTING CAMERA...");
            display->draw(canvas);
        }
        const double boot_splash_ms = ms_since(t_launch);

        // 2. Discover .cube LUTs and load existing ~/.config/filmbox/settings.json.
        auto luts = fb::discover_luts(exe_dir);
        auto filters = fb::build_filter_list(luts);
        fb::Settings settings = fb::load_settings(settings_path, filters);

        // Apply optional diagnostic CLI overrides without dirtying saved settings.
        if (opt.override_res) settings.resolution = *opt.override_res;
        if (opt.override_video) settings.video = *opt.override_video;
        if (opt.override_fps) settings.preview_fps = *opt.override_fps;
        if (opt.override_zoom) settings.zoom = *opt.override_zoom;
        if (opt.override_rot) settings.rotation = *opt.override_rot;
        if (opt.override_filter) {
            if (std::find(filters.begin(), filters.end(), *opt.override_filter) == filters.end()) {
                throw std::runtime_error("unknown --filter: " + *opt.override_filter);
            }
            settings.filter = *opt.override_filter;
        }
        if (opt.override_render) settings.render = *opt.override_render;
        if (opt.override_colour_fix) settings.colour_fix = *opt.override_colour_fix;
        if (opt.override_ev) settings.ev = *opt.override_ev;
        if (opt.override_wb) settings.wb_mode = *opt.override_wb;
        if (opt.override_hdr) settings.ultra_hdr = *opt.override_hdr;

        if (opt.diagnose) {
            auto lowmem = fb::resolve_low_memory_yaml(exe_dir);
            auto tuning = fb::resolve_tuning_file(exe_dir);
            auto alsa = opt.audio_device.empty() ? fb::detect_alsa_capture_device() : opt.audio_device;
            std::cout << "FilmBox Native " << kVersion << "\n";
            std::cout << "exe_dir=" << exe_dir.string() << "\n";
            std::cout << "settings_path=" << settings_path.string()
                      << " exists=" << (fs::exists(settings_path) ? "yes" : "no") << "\n";
            std::cout << "media_root=" << media_root.string() << "\n";
            std::cout << "log_path=" << fb::Logger::instance().path().string() << "\n";
            std::cout << "low_memory_yaml=" << (lowmem ? lowmem->string() : "none") << "\n";
            std::cout << "tuning_file=" << (tuning ? tuning->string() : "default") << "\n";
            std::cout << "alsa_capture=" << (alsa.empty() ? "none" : alsa) << "\n";
            auto alsa_play = fb::detect_alsa_playback_device();
            std::cout << "alsa_playback=" << (alsa_play.empty() ? "default" : alsa_play) << "\n";
            fb::ImuMonitor imu_diag;
            imu_diag.probe();
            imu_diag.set_rotation(settings.rotation);
            imu_diag.set_offsets(static_cast<float>(settings.level_roll_offset),
                                 static_cast<float>(settings.level_pitch_offset));
            const auto &ii = imu_diag.info();
            std::cout << "imu=" << (ii.available ? "ok" : "none")
                      << " name=" << (ii.name.empty() ? "none" : ii.name)
                      << " sysfs=" << (ii.sysfs_dir.empty() ? "none" : ii.sysfs_dir.string())
                      << " dev=" << (ii.dev_node.empty() ? "none" : ii.dev_node.string())
                      << " gyro=" << (ii.has_gyro ? "yes" : "no")
                      << " note=" << ii.note << "\n";
            if (auto p = imu_diag.sample_once()) {
                std::ostringstream is;
                is << std::fixed << std::setprecision(2)
                   << "accel(" << p->raw_accel_ms2.x << "," << p->raw_accel_ms2.y << "," << p->raw_accel_ms2.z << ")"
                   << " roll=" << p->roll_deg << "deg pitch=" << p->pitch_deg << "deg"
                   << " orient=" << (p->portrait > 0 ? "PORT_CW" : (p->portrait < 0 ? "PORT_CCW" : "LAND"))
                   << " overhead=" << (p->overhead ? 1 : 0)
                   << " locked=" << (p->locked ? 1 : 0);
                std::cout << "imu_sample=" << is.str() << "\n";
            }
            std::cout << "lan_ip=" << fb::detect_lan_ip() << "\n";
            std::cout << "luts_found=" << luts.size() << "\n";
            std::cout << "settings.filter=" << settings.filter
                      << " res=" << settings.res_preset().label
                      << " video=" << settings.video_preset().label
                      << " fps=" << settings.preview_fps
                      << " rot=" << settings.rotation
                      << " zoom=" << settings.zoom
                      << " clean_ui=" << (settings.clean_ui ? "true" : "false")
                      << " lut_full_res=" << (settings.lut_full_res ? "true" : "false")
                      << " colour_fix=" << settings.colour_fix
                      << " render=" << settings.render
                      << " date_stamp=" << (settings.date_stamp ? "true" : "false")
                      << " quick_review=" << (settings.quick_review ? "true" : "false")
                      << " review_ms=" << settings.quick_review_ms
                      << " framing=" << settings.view_framing
                      << " ev=" << fb::format_ev_value(settings.ev)
                      << " wb=" << fb::kWbModeNames[static_cast<size_t>(std::clamp(settings.wb_mode, 0, 5))]
                      << " wb_shift=" << settings.wb_shift_r << "," << settings.wb_shift_b
                      << " ultra_hdr=" << (settings.ultra_hdr ? "true" : "false")
                      << " level_guide=" << (settings.level_guide ? "true" : "false")
                      << " level_off=" << settings.level_roll_offset << "," << settings.level_pitch_offset
                      << " roll=" << settings.roll_number << ":" << settings.roll_exp << "/36\n";
            std::cout << "mem=" << fb::mem_snapshot() << " " << fb::proc_mem_str() << "\n";
            return 0;
        }

        fb::SoundEngine sound_engine;
        if (!opt.headless) {
            sound_engine.init(settings_path.parent_path(), settings.sound);
        }
        fb::KeyboardHandle kb;
        if (!opt.headless) {
            kb = fb::open_keyboard(opt.key_path);
        }
        fb::ImuMonitor imu;
        if (!opt.headless) {
            imu.probe();
            imu.set_rotation(settings.rotation);
            imu.set_offsets(static_cast<float>(settings.level_roll_offset),
                            static_cast<float>(settings.level_pitch_offset));
            if (imu.available()) {
                imu.start();
            }
            const auto &ii = imu.info();
            fb::log_event("IMU",
                          std::string("available=") + (ii.available ? "1" : "0") +
                              " name=" + (ii.name.empty() ? "none" : ii.name) +
                              " gyro=" + (ii.has_gyro ? "1" : "0") +
                              " note=" + ii.note);
        }

        {
            std::ostringstream boot_msg;
            boot_msg << "native=" << kVersion
                     << " splash_ms=" << std::fixed << std::setprecision(1) << boot_splash_ms
                     << " settings=" << settings_path.string()
                     << " filter=" << settings.filter
                     << " render=" << settings.render
                     << " cf=" << settings.colour_fix
                     << " res=" << settings.res_preset().label
                     << " video=" << settings.video_preset().label
                     << " fps=" << settings.preview_fps
                     << " zoom=" << settings.zoom
                     << " luts=" << luts.size()
                     << " held=" << held_helpers.size()
                     << " " << fb::proc_mem_str()
                     << " | " << fb::mem_snapshot();
            fb::log_event("BOOT", boot_msg.str());
            std::cout << "BOOT " << boot_msg.str() << "\n";
        }

        // 3. Start libcamera 25fps viewfinder (1640x1232 binned -> 226x170 4:3 full-FOV or 320x170 wide).
        fb::CameraEngine camera;
        const auto cam_info = camera.start(exe_dir, settings.rotation, settings.zoom,
                                           settings.view_framing != "wide",
                                           settings.ev, settings.wb_mode);
        {
            std::ostringstream s;
            s << "cam=" << cam_info.camera_id
              << " preview=" << cam_info.preview_w << "x" << cam_info.preview_h
              << " fmt=" << cam_info.preview_format
              << " stride=" << cam_info.preview_stride
              << " bufs=" << cam_info.preview_buffers
              << " hw_rot180=" << (cam_info.hw_rotate180 ? 1 : 0)
              << " mgr_ms=" << std::fixed << std::setprecision(1) << cam_info.manager_start_ms
              << " start_ms=" << cam_info.preview_start_ms
              << " lowmem=" << (cam_info.config_file.empty() ? "default" : cam_info.config_file)
              << " tuning=" << (cam_info.tuning_file.empty() ? "default" : cam_info.tuning_file)
              << " " << fb::proc_mem_str()
              << " | " << fb::mem_snapshot();
            fb::log_event("STREAM", s.str());
            std::cout << "STREAM " << s.str() << "\n";
        }

        fb::UiState ui;
        ui.has_luts = !luts.empty();
        if (opt.record_seconds > 0) ui.mode = fb::Mode::Video;
        else if (opt.lapse_seconds > 0) ui.mode = fb::Mode::Timelapse;

        fb::SettingsDebounce debounce;
        const bool can_persist_settings = (!opt.headless || !opt.settings_path.empty()) &&
                                          !opt.override_res && !opt.override_video &&
                                          !opt.override_fps && !opt.override_zoom &&
                                          !opt.override_rot && !opt.override_filter &&
                                          !opt.override_render && !opt.override_colour_fix &&
                                          !opt.override_ev && !opt.override_wb && !opt.override_hdr &&
                                          opt.record_seconds == 0 && opt.lapse_seconds == 0;
        auto mark_dirty = [&]() {
            if (can_persist_settings) debounce.mark(steady_clock::now());
        };
        auto flush_settings = [&](bool force) {
            if (!can_persist_settings) return;
            if (!force && !debounce.due(steady_clock::now())) return;
            if (force && !debounce.pending()) return;
            try {
                if (fb::save_settings(settings_path, settings)) {
                    fb::log_event("SETTINGS", "saved " + settings_path.string());
                }
                debounce.saved();
            } catch (const std::exception &e) {
                debounce.failed(steady_clock::now());
                fb::log_event("ERR", std::string("settings save failed: ") + e.what());
            }
        };

        auto status_until = steady_clock::now();
        auto set_status = [&](std::string msg, int sec = 3, bool is_err = false) {
            ui.status = std::move(msg);
            ui.status_error = is_err;
            status_until = steady_clock::now() + seconds(sec);
        };

        Overlay overlay = Overlay::None;
        bool wifi_return_to_gallery = false;
        bool help_return_to_settings = false;
        size_t look_sel = 0;
        size_t mode_sel = 0;
        size_t settings_sel = 0;
        size_t help_sel = 0;

        std::unique_ptr<fb::NativeGallery> gallery;
        std::unique_ptr<fb::WifiShareServer> wifi_server;
        fb::VideoRecorder video_rec;
        fb::TimelapseSession timelapse;

        fb::PreviewFrame frame;
        fb::VideoFrame vframe;
        std::vector<uint8_t> video_preview_rgb;

        bool got_first = false;
        double first_frame_ms = 0.0;
        auto t_first = steady_clock::now();
        auto t_last_frame = t_first;
        auto t_period = t_first;
        auto t_next_draw = t_first;
        auto t_last_overlay_draw = t_first - seconds(1);
        auto t_last_shot = t_first;
        auto t_auto_task_done = t_first;
        bool has_drawn_frame = false;

        bool auto_rec_started = false;
        bool auto_rec_done = false;
        bool auto_rec_ok = false;
        bool auto_lapse_started = false;
        bool auto_lapse_done = false;
        bool auto_lapse_ok = false;
        auto t_lapse_start = t_first;

        size_t period_cam_frames = 0;
        size_t period_draw_frames = 0;
        size_t period_dropped = 0;
        size_t total_cam_frames = 0;
        size_t total_draw_frames = 0;
        size_t total_dropped = 0;
        double active_preview_sec = 0.0;
        unsigned shots_taken = 0;
        int exit_code = 0;

        fb::FilmRenderer film_renderer;
        std::shared_ptr<const fb::CubeLut> preview_lut;
        std::string preview_lut_filter;
        std::vector<uint8_t> graded_preview;

        // Analog film ritual state (non-blocking Quick Review & 36-frame Roll Rewind)
        bool quick_review_active = false;
        auto quick_review_until = t_first;
        std::vector<uint8_t> review_rgb;
        uint32_t review_w = 0;
        uint32_t review_h = 0;
        std::string review_badge;
        bool roll_rewind_pending = false;
        bool roll_rewind_active = false;
        auto roll_rewind_start = t_first;
        int roll_rewind_finished_num = 1;

        // Long-press ESC (3.0 s, matching Cardputer Zero app convention) to exit from live viewfinder
        bool esc_hold_active = false;
        auto esc_hold_start = t_first;
        constexpr int kEscHoldExitMs = 3000;

        auto finish_roll_rewind = [&]() {
            roll_rewind_active = false;
            roll_rewind_pending = false;
            settings.roll_exp = 0;
            settings.roll_number = (settings.roll_number % 99) + 1;
            mark_dirty();
            char rb[40];
            std::snprintf(rb, sizeof(rb), "ROLL #%02d LOADED (36 EXP)", settings.roll_number);
            set_status(rb, 3, false);
        };

        auto start_roll_rewind = [&]() {
            roll_rewind_pending = false;
            roll_rewind_active = true;
            roll_rewind_start = steady_clock::now();
            roll_rewind_finished_num = settings.roll_number;
            if (!opt.headless) {
                sound_engine.play(fb::SoundId::FilmRewind, settings.sound);
            }
        };

        auto reset_preview_clocks = [&]() {
            const auto now = steady_clock::now();
            t_last_frame = now;
            t_period = now;
            t_next_draw = now;
            period_cam_frames = 0;
            period_draw_frames = 0;
            period_dropped = 0;
        };

        auto drain_stale_keys = [&]() {
            if (kb.fd) {
                input_event stale{};
                while (::read(kb.fd.n, &stale, sizeof(stale)) == static_cast<ssize_t>(sizeof(stale))) {}
            }
        };

        auto find_lut_path = [&](std::string_view filter) -> std::optional<fs::path> {
            if (!filter.starts_with(fb::kLutPrefix)) return std::nullopt;
            std::string_view stem = filter.substr(fb::kLutPrefix.size());
            for (const auto &entry : luts) {
                if (entry.stem == stem) return entry.path;
            }
            return std::nullopt;
        };

        auto ensure_preview_lut = [&](const std::string &filter_name) -> const fb::CubeLut * {
            if (preview_lut_filter == filter_name) {
                return preview_lut.get();
            }
            preview_lut_filter = filter_name;
            preview_lut.reset();
            if (auto lp = find_lut_path(filter_name)) {
                try {
                    preview_lut = fb::get_cached_lut(*lp);
                } catch (const std::exception &e) {
                    fb::log_event("ERR", std::string("preview LUT load failed: ") + e.what());
                }
            }
            return preview_lut.get();
        };

        auto sync_imu_active = [&]() {
            const bool want = imu.available() && settings.level_guide &&
                              overlay == Overlay::None &&
                              !quick_review_active && !roll_rewind_active && !ui.busy;
            imu.set_active(want);
        };
        sync_imu_active();

        auto draw_current_frame = [&]() {
            if (!display) return;
            sync_imu_active();
            ui.imu_available = imu.available();
            const bool show_level = imu.available() && settings.level_guide &&
                                    overlay == Overlay::None &&
                                    !quick_review_active && !roll_rewind_active && !ui.busy;
            if (show_level) {
                const auto pose = imu.snapshot();
                ui.level_valid = pose.valid;
                ui.level_locked = pose.locked;
                ui.level_overhead = pose.overhead;
                ui.level_portrait = pose.portrait;
                ui.level_roll_deg = pose.roll_deg;
                ui.level_pitch_deg = pose.pitch_deg;
                ui.level_flat_x_deg = pose.flat_x_deg;
                ui.level_flat_y_deg = pose.flat_y_deg;
                ui.hide_level_overlay = false;
            } else {
                ui.level_valid = false;
                ui.hide_level_overlay = true;
            }
            ui.filter_count = filters.size();
            auto fit = std::find(filters.begin(), filters.end(), settings.filter);
            ui.filter_idx = (fit != filters.end()) ? static_cast<size_t>(fit - filters.begin()) : 0u;
            ui.active_engine = (settings.render == "gpu") ? "GPU" : "CPU";
            if (overlay == Overlay::Help) {
                fb::draw_help_overlay(canvas, help_sel);
            } else if (overlay == Overlay::LookPicker) {
                const uint8_t *prev_ptr = nullptr;
                uint32_t pw = 0, ph = 0;
                bool pbgr = false;
                if (has_drawn_frame && !frame.pixels.empty() && look_sel < filters.size()) {
                    const std::string &cand = filters[look_sel];
                    const fb::CubeLut *plut = ensure_preview_lut(cand);
                    if (plut != nullptr || settings.colour_fix > 0 ||
                        settings.wb_shift_r != 0 || settings.wb_shift_b != 0) {
                        fb::grade_preview_rgb(frame.pixels.data(), frame.w, frame.h, frame.bgr,
                                              plut, settings.colour_fix, graded_preview,
                                              settings.wb_shift_r, settings.wb_shift_b);
                        prev_ptr = graded_preview.data();
                        pw = frame.w; ph = frame.h; pbgr = false;
                    } else {
                        prev_ptr = frame.pixels.data();
                        pw = frame.w; ph = frame.h; pbgr = frame.bgr;
                    }
                }
                fb::draw_look_picker(canvas, filters, look_sel, settings.filter, prev_ptr, pw, ph, pbgr);
            } else if (overlay == Overlay::ModeMenu) {
                fb::draw_mode_menu(canvas, ui.mode, mode_sel);
            } else if (overlay == Overlay::SettingsMenu) {
                fb::draw_settings_menu(canvas, settings, settings_sel, ui.imu_available);
            } else if (overlay == Overlay::Gallery && gallery) {
                gallery->draw(canvas);
            } else if (overlay == Overlay::WifiShare && wifi_server) {
                wifi_server->draw_overlay(canvas, !wifi_return_to_gallery && ui.mode == fb::Mode::Photo);
            } else if (overlay == Overlay::PairViewfinder && wifi_server) {
                wifi_server->draw_pair_overlay(canvas);
            } else if (roll_rewind_active) {
                const double elapsed = duration<double>(steady_clock::now() - roll_rewind_start).count();
                const float prog = static_cast<float>(std::clamp(elapsed / 1.15, 0.0, 1.0));
                const int disp_exp = (prog < 0.78f)
                                         ? std::max(0, static_cast<int>(std::lround(
                                                           static_cast<float>(fb::kRollCapacity) * (1.0f - prog / 0.78f))))
                                         : 0;
                fb::draw_roll_rewind_ceremony(canvas, settings, ui, roll_rewind_finished_num, disp_exp, prog);
            } else if (quick_review_active && !review_rgb.empty()) {
                fb::draw_quick_review(canvas, settings, ui, review_rgb.data(), review_w, review_h, review_badge);
                if (overlay == Overlay::LiveView && wifi_server)
                    wifi_server->publish(review_rgb.data(), review_w, review_h, false);
            } else if (video_rec.active() && !video_preview_rgb.empty()) {
                fb::draw_live_ui(canvas, settings, ui, video_preview_rgb.data(), canvas.w, canvas.h, false);
            } else if (has_drawn_frame && !frame.pixels.empty()) {
                const bool grade_mode = (ui.mode == fb::Mode::Photo || ui.mode == fb::Mode::Timelapse);
                const fb::CubeLut *plut = grade_mode ? ensure_preview_lut(settings.filter) : nullptr;
                const bool need_grade = grade_mode && (plut != nullptr || settings.colour_fix > 0 ||
                                                       settings.wb_shift_r != 0 || settings.wb_shift_b != 0);
                if (need_grade) {
                    fb::grade_preview_rgb(frame.pixels.data(), frame.w, frame.h, frame.bgr,
                                          plut, settings.colour_fix, graded_preview,
                                          settings.wb_shift_r, settings.wb_shift_b);
                }
                const auto *pixels = need_grade ? graded_preview.data() : frame.pixels.data();
                const bool bgr = !need_grade && frame.bgr;
                if (overlay == Overlay::LiveView && !ui.busy)
                    wifi_server->publish(pixels, frame.w, frame.h, bgr);
                fb::draw_live_ui(canvas, settings, ui, pixels, frame.w, frame.h, bgr);
                if (overlay == Overlay::LiveView) {
                    const auto badge = "LIVE " + wifi_server->host_port() + "  " + std::to_string(wifi_server->viewers());
                    canvas.rect(3, 19, 4 * badge.size() + 6, 9, 0);
                    canvas.text3(6, 21, badge, fb::palette::kMint);
                }
            } else {
                fb::draw_live_ui(canvas, settings, ui, nullptr, 0, 0, false);
            }
            display->draw(canvas);
        };

        // ----- Gallery & Wi-Fi Share Transitions -----
        auto open_gallery = [&]() {
            if (video_rec.active() || timelapse.active()) {
                set_status("STOP RECORDING FIRST", 2, true);
                return;
            }
            if (got_first && period_cam_frames > 0) {
                active_preview_sec += duration<double>(steady_clock::now() - t_period).count();
            }
            camera.pause_preview();
            gallery = std::make_unique<fb::NativeGallery>(media_root, canvas.w, canvas.h);
            overlay = Overlay::Gallery;
            wifi_return_to_gallery = false;
            t_last_overlay_draw = steady_clock::now() - seconds(1);
            draw_current_frame();
        };

        auto close_gallery = [&]() {
            gallery.reset();
            overlay = Overlay::None;
            wifi_return_to_gallery = false;
            fb::reclaim_heap();
            camera.resume_preview();
            reset_preview_clocks();
            drain_stale_keys();
        };

        auto open_wifi_share = [&](bool from_gallery) {
            if (video_rec.active() || timelapse.active()) {
                set_status("STOP RECORDING FIRST", 2, true);
                return;
            }
            wifi_return_to_gallery = from_gallery;
            if (!from_gallery) {
                if (got_first && period_cam_frames > 0) {
                    active_preview_sec += duration<double>(steady_clock::now() - t_period).count();
                }
                camera.pause_preview();
            }
            wifi_server = std::make_unique<fb::WifiShareServer>(media_root, opt.wifi_port, opt.luts_dir);
            std::string err;
            if (!wifi_server->start(&err)) {
                wifi_server.reset();
                set_status("WIFI ERR: " + err, 4, true);
                if (!from_gallery) {
                    camera.resume_preview();
                    reset_preview_clocks();
                }
                return;
            }
            overlay = Overlay::WifiShare;
            t_last_overlay_draw = steady_clock::now() - seconds(1);
            draw_current_frame();
        };

        auto close_wifi_share = [&]() {
            bool reload_luts = false;
            if (wifi_server) {
                wifi_server->stop();
                reload_luts = wifi_server->consume_luts_changed();
                wifi_server.reset();
            }
            if (reload_luts) {
                luts = fb::discover_luts(exe_dir);
                filters = fb::build_filter_list(luts);
                ui.has_luts = !luts.empty();
                preview_lut_filter.clear();
                preview_lut.reset();
                if (std::find(filters.begin(), filters.end(), settings.filter) == filters.end()) {
                    settings.filter = "NORMAL";
                    mark_dirty();
                }
                if (look_sel >= filters.size()) look_sel = 0;
                set_status("LUTS UPDATED (" + std::to_string(luts.size()) + ")", 3, false);
            }
            if (wifi_return_to_gallery && gallery) {
                overlay = Overlay::Gallery;
                t_last_overlay_draw = steady_clock::now() - seconds(1);
                draw_current_frame();
            } else {
                const bool paused = overlay == Overlay::WifiShare || overlay == Overlay::PairViewfinder;
                overlay = Overlay::None;
                fb::reclaim_heap();
                if (paused) camera.resume_preview();
                reset_preview_clocks();
                drain_stale_keys();
            }
            wifi_return_to_gallery = false;
        };

        // ----- Photo Capture (with Full 5-Piece Fujifilm X100 Film Ritual) -----
        auto do_capture_photo = [&](bool remote = false) {
            const bool live = overlay == Overlay::LiveView && wifi_server;
            if (live && !wifi_server->begin_capture(remote)) {
                if (!remote) set_status("CAMERA BUSY", 1, false);
                return;
            }
            const auto &preset = settings.res_preset();
            const bool is_8mp = (preset.w == fb::kSensorW && preset.h == fb::kSensorH);
            const auto lut_path = find_lut_path(settings.filter);
            const fs::path dest = fb::reserve_photo_path(media_root, is_8mp, "jpg");
            const bool interactive_ritual = (display != nullptr && !opt.headless && opt.shots == 0);

            quick_review_active = false;
            roll_rewind_active = false;
            roll_rewind_pending = false;

            // Sync UI dial indices before painting shutter & darkroom frames
            ui.filter_count = filters.size();
            auto fit_cur = std::find(filters.begin(), filters.end(), settings.filter);
            ui.filter_idx = (fit_cur != filters.end()) ? static_cast<size_t>(fit_cur - filters.begin()) : 0u;
            ui.active_engine = (settings.render == "gpu") ? "GPU" : "CPU";
            ui.busy = true;
            sync_imu_active();

            // Snapshot frozen live-viewfinder frame for curtain blink & darkroom develop canvas
            std::vector<uint8_t> frozen_rgb;
            uint32_t frozen_w = 0, frozen_h = 0;
            bool frozen_bgr = false;
            if (interactive_ritual && has_drawn_frame && !frame.pixels.empty()) {
                if (!graded_preview.empty() && graded_preview.size() == frame.pixels.size()) {
                    frozen_rgb = graded_preview;
                    frozen_bgr = false;
                } else {
                    frozen_rgb = frame.pixels;
                    frozen_bgr = frame.bgr;
                }
                frozen_w = frame.w;
                frozen_h = frame.h;
            }

            // 1. Instant X100 whisper-crisp leaf shutter sound + 72 ms mechanical curtain blink
            if (!opt.headless) {
                sound_engine.play(fb::SoundId::Shutter, settings.sound);
            }
            if (interactive_ritual) {
                static constexpr std::array<float, 3> kCurtainFracs{0.58f, 1.00f, 0.28f};
                static constexpr std::array<int, 3> kCurtainMs{22, 28, 22};
                for (size_t i = 0; i < kCurtainFracs.size(); ++i) {
                    fb::draw_shutter_curtain(canvas, settings, ui,
                                             frozen_rgb.empty() ? nullptr : frozen_rgb.data(),
                                             frozen_w, frozen_h, frozen_bgr, kCurtainFracs[i]);
                    display->draw(canvas);
                    std::this_thread::sleep_for(milliseconds(kCurtainMs[i]));
                }
            } else {
                set_status(std::string(lut_path ? "FILM " : "CAPTURING ") + preset.label + "...", 10, false);
                if (display && has_drawn_frame) draw_current_frame();
            }

            try {
                fb::JpegEncodeResult jpg_res{};
                fb::UnifiedRenderResult film_res{};
                fb::GainMapResult gm_res{};
                double cf_ms = 0.0;
                double date_ms = 0.0;
                double gm_ms = 0.0;
                bool parallel_jpeg = false;
                double file_on_disk_ms = 0.0;
                std::string used_engine = "none";
                const auto t_shutter = steady_clock::now();
                if (got_first && period_cam_frames > 0) {
                    active_preview_sec += duration<double>(t_shutter - t_period).count();
                }

                // 2. Concurrent 35mm darkroom develop animation (runs ONLY RGB565 Canvas->fb0
                //    in a tiny helper thread so VC4 EGL stays strictly on the main thread: AGENTS.md §2.2!)
                std::atomic<int> dev_stage{0};
                std::atomic<bool> anim_stop{false};
                const fb::Settings anim_settings = settings;
                const fb::UiState anim_ui = ui;
                const std::string film_code = fb::film_card_style(settings.filter).code;
                const std::string res_lbl = preset.label;
                std::thread anim_thread;
                struct AnimJoiner {
                    std::atomic<bool> &stop_flag;
                    std::thread &th;
                    ~AnimJoiner() {
                        stop_flag.store(true, std::memory_order_relaxed);
                        if (th.joinable()) th.join();
                    }
                } anim_guard{anim_stop, anim_thread};

                if (interactive_ritual) {
                    anim_thread = std::thread([&]() {
                        fb::Canvas anim_canvas(canvas.w, canvas.h);
                        const auto t0 = steady_clock::now();
                        while (!anim_stop.load(std::memory_order_relaxed)) {
                            const double el_ms = duration<double, std::milli>(steady_clock::now() - t0).count();
                            const int stg = dev_stage.load(std::memory_order_relaxed);
                            float prog = 0.06f;
                            std::string lbl;
                            if (stg == 0) {
                                prog = static_cast<float>(std::min(0.38, 0.06 + el_ms / 1200.0));
                                lbl = "EXPOSING " + res_lbl + "...";
                            } else if (stg == 1) {
                                prog = static_cast<float>(std::min(0.86, 0.38 + std::max(0.0, el_ms - 320.0) / 1450.0));
                                lbl = "DEVELOPING " + film_code + "...";
                            } else {
                                prog = static_cast<float>(std::min(0.97, 0.86 + std::max(0.0, el_ms - 950.0) / 1200.0));
                                lbl = "FIXING FILM...";
                            }
                            fb::draw_film_develop_frame(anim_canvas, anim_settings, anim_ui,
                                                        frozen_rgb.empty() ? nullptr : frozen_rgb.data(),
                                                        frozen_w, frozen_h, frozen_bgr, prog, lbl);
                            display->draw(anim_canvas);
                            for (int s = 0; s < 5 && !anim_stop.load(std::memory_order_relaxed); ++s) {
                                std::this_thread::sleep_for(milliseconds(11));
                            }
                        }
                    });
                }

                review_rgb.clear();
                review_w = 0;
                review_h = 0;
                uint32_t saved_w = 0, saved_h = 0;
                fb::log_event("CAPTURE_START", "path=" + dest.string() + " " +
                              fb::proc_mem_str() + " | " + fb::mem_snapshot());

                auto cap = camera.capture_still(
                    preset.w, preset.h, settings.zoom, opt.ae_budget_ms,
                    [&](fb::RgbImage &img, const fb::HdrBracketData &hdr_b) {
                        dev_stage.store(1, std::memory_order_relaxed);
                        // Optional env-gated lossless PPM + metadata dump for HDR/halation calibration
                        // (zero overhead when FILMBOX_DUMP_HDR_RAW is unset).
                        const char *hdr_dump_env = std::getenv("FILMBOX_DUMP_HDR_RAW");
                        const bool do_hdr_dump = (hdr_dump_env != nullptr && *hdr_dump_env != '\0');
                        fs::path hdr_dump_dir;
                        std::string hdr_dump_stem;
                        fb::HdrRawDiagStats hdr_diag{};
                        double hdr_dump_ms = 0.0;
                        if (do_hdr_dump) {
                            const auto t_dmp = steady_clock::now();
                            try {
                                hdr_dump_dir = fs::path(hdr_dump_env);
                                hdr_dump_stem = dest.stem().string();
                                hdr_diag = fb::compute_hdr_raw_diag_stats(img, hdr_b.dark_small);
                                fb::write_ppm_p6(img, hdr_dump_dir / (hdr_dump_stem + "_raw0.ppm"));
                                if (!hdr_b.dark_small.empty()) {
                                    fb::write_ppm_p6(hdr_b.dark_small, hdr_dump_dir / (hdr_dump_stem + "_dark.ppm"));
                                }
                            } catch (const std::exception &e) {
                                fb::log_event("HDR_DUMP", std::string("ppm write failed: ") + e.what());
                            }
                            hdr_dump_ms += ms_since(t_dmp);
                        }
                        // Snapshot 1/4-scale pre-LUT raw0 BEFORE render_lut() / colour_fix mutates `img`,
                        // so Ultra HDR Gain Map compares raw0 vs -2 EV dark in the exact same IMX219 ISP domain!
                        fb::RgbImage raw0_small;
                        if (settings.ultra_hdr) {
                            const uint32_t gw = !hdr_b.dark_small.empty() ? hdr_b.dark_small.w : std::max<uint32_t>(32u, img.w / 4u);
                            const uint32_t gh = !hdr_b.dark_small.empty() ? hdr_b.dark_small.h : std::max<uint32_t>(24u, img.h / 4u);
                            raw0_small = fb::downsample_rgb_box(img, gw, gh, 4);
                        }
                        if (lut_path) {
                            film_res = film_renderer.render_lut(
                                img, *lut_path, settings.colour_fix, settings.render,
                                /*halation=*/true, fb::kDefaultGrainStrength,
                                settings.wb_shift_r, settings.wb_shift_b);
                            used_engine = film_res.engine;
                        } else {
                            cf_ms = fb::apply_colour_fix_rgb(img, settings.colour_fix, 4,
                                                             settings.wb_shift_r, settings.wb_shift_b);
                            used_engine = (settings.colour_fix > 0 || settings.wb_shift_r != 0 || settings.wb_shift_b != 0)
                                              ? "skyfix"
                                              : "none";
                        }
                        const double eff_stops = hdr_b.actual_stops_total >= 0.6
                                                     ? hdr_b.actual_stops_total : hdr_b.actual_stops;
                        fb::RgbImage guide;
                        if (settings.ultra_hdr) {
                            const auto start = steady_clock::now();
                            guide = fb::make_hdr_guide(img, hdr_b.dark_small, eff_stops);
                            gm_ms = ms_since(start);
                        }
                        fb::DateStampRect ds_rect{};
                        if (settings.date_stamp) {
                            const auto start = steady_clock::now();
                            fb::apply_quartz_date_stamp(img, {}, &ds_rect);
                            date_ms = ms_since(start);
                        }

                        // The stamped RGB buffer is read-only until get(). The HDR
                        // path uses only pre-stamp thumbnails. Defer compression on
                        // low memory to avoid overlapping JPEG and filter scratch.
                        std::future<std::pair<std::vector<uint8_t>, double>> primary;
                        if (settings.ultra_hdr) {
                            const auto policy = fb::read_meminfo().avail_mb >= 80
                                ? std::launch::async | std::launch::deferred : std::launch::deferred;
                            primary = std::async(policy, [&img] {
                                const auto start = steady_clock::now();
                                auto bytes = fb::encode_jpeg_memory(img.pixels.data(), img.w, img.h,
                                                                    img.w * 3u, fb::PixelOrder::RGB, 93);
                                return std::make_pair(std::move(bytes), ms_since(start));
                            });
                            parallel_jpeg = primary.wait_for(milliseconds(0)) != std::future_status::deferred;
                            const auto start = steady_clock::now();
                            gm_res = fb::compute_hdr_gain_map_from_guide(guide, hdr_b.dark_small, eff_stops,
                                                                         raw0_small, lut_path.has_value());
                            raw0_small = {};
                            guide = {};
                            gm_ms += ms_since(start);
                        }
                        if (do_hdr_dump) {
                            const auto t_meta = steady_clock::now();
                            try {
                                fs::create_directories(hdr_dump_dir);
                                const fs::path meta_path = hdr_dump_dir / (hdr_dump_stem + "_meta.txt");
                                std::ofstream mf(meta_path, std::ios::binary | std::ios::trunc);
                                mf << std::fixed << std::setprecision(4)
                                   << "stem=" << hdr_dump_stem << "\n"
                                   << "dest=" << dest.string() << "\n"
                                   << "filter=" << settings.filter << "\n"
                                   << "engine=" << used_engine << "\n"
                                   << "colour_fix=" << settings.colour_fix << "\n"
                                   << "ev=" << fb::format_ev_value(settings.ev) << "\n"
                                   << "wb_mode=" << fb::kWbModeShort[static_cast<size_t>(std::clamp(settings.wb_mode, 0, 5))] << "\n"
                                   << "wb_shift=" << settings.wb_shift_r << "," << settings.wb_shift_b << "\n"
                                   << "ultra_hdr=" << (settings.ultra_hdr ? 1 : 0) << "\n"
                                   << "date_stamp=" << (settings.date_stamp ? 1 : 0) << "\n"
                                   << "date_stamp_hdr_glow=" << (settings.date_stamp_hdr_glow ? 1 : 0) << "\n"
                                   << "zoom=" << settings.zoom << "\n"
                                   << "raw0_size=" << img.w << "x" << img.h << "\n"
                                   << "dark_size=" << hdr_b.dark_small.w << "x" << hdr_b.dark_small.h << "\n"
                                   << "ev0_exposure_us=" << hdr_b.ev0_exposure_us << "\n"
                                   << "ev0_analogue_gain=" << hdr_b.ev0_analogue_gain << "\n"
                                   << "ev0_digital_gain=" << hdr_b.ev0_digital_gain << "\n"
                                   << "ev0_colour_gains=" << hdr_b.ev0_colour_gains[0] << "," << hdr_b.ev0_colour_gains[1] << "\n"
                                   << "ev0_colour_temp=" << hdr_b.ev0_colour_temp << "\n"
                                   << "ev0_lux=" << hdr_b.ev0_lux << "\n"
                                   << "dark_bracket_frames=" << hdr_b.bracket_frames << "\n"
                                   << "dark_bracket_ms=" << hdr_b.bracket_ms << "\n"
                                   << "dark_exposure_us=" << hdr_b.dark_exposure_us << "\n"
                                   << "dark_analogue_gain=" << hdr_b.dark_analogue_gain << "\n"
                                   << "dark_digital_gain=" << hdr_b.dark_digital_gain << "\n"
                                   << "dark_colour_gains=" << hdr_b.dark_colour_gains[0] << "," << hdr_b.dark_colour_gains[1] << "\n"
                                   << "dark_colour_temp=" << hdr_b.dark_colour_temp << "\n"
                                   << "dark_lux=" << hdr_b.dark_lux << "\n"
                                   << "actual_stops_ag=" << hdr_b.actual_stops << "\n"
                                   << "actual_stops_total=" << hdr_b.actual_stops_total << "\n"
                                   << "raw0_mean_luma=" << hdr_diag.raw0_mean_luma << "\n"
                                   << "dark_mean_luma=" << hdr_diag.dark_mean_luma << "\n"
                                   << "clipped_r250_pct=" << hdr_diag.clipped_r250_pct << "\n"
                                   << "clipped_g250_pct=" << hdr_diag.clipped_g250_pct << "\n"
                                   << "clipped_b250_pct=" << hdr_diag.clipped_b250_pct << "\n"
                                   << "clipped_any250_pct=" << hdr_diag.clipped_any250_pct << "\n"
                                   << "clipped_all250_pct=" << hdr_diag.clipped_all250_pct << "\n"
                                   << "clipped_any254_pct=" << hdr_diag.clipped_any254_pct << "\n"
                                   << "eff_ratio_mid_n=" << hdr_diag.mid_samples << "\n"
                                   << "eff_ratio_mid_p10=" << hdr_diag.eff_ratio_mid_p10 << "\n"
                                   << "eff_ratio_mid_p50=" << hdr_diag.eff_ratio_mid_p50 << "\n"
                                   << "eff_ratio_mid_p90=" << hdr_diag.eff_ratio_mid_p90 << "\n"
                                   << "eff_ratio_hi_n=" << hdr_diag.hi_samples << "\n"
                                   << "eff_ratio_hi_p10=" << hdr_diag.eff_ratio_hi_p10 << "\n"
                                   << "eff_ratio_hi_p50=" << hdr_diag.eff_ratio_hi_p50 << "\n"
                                   << "eff_ratio_hi_p90=" << hdr_diag.eff_ratio_hi_p90 << "\n"
                                   << "nearwhite_n=" << hdr_diag.nearwhite_samples << "\n"
                                   << "y_dark_nearwhite_p50=" << hdr_diag.y_dark_nearwhite_p50 << "\n"
                                   << "y_dark_nearwhite_p90=" << hdr_diag.y_dark_nearwhite_p90 << "\n"
                                   << "gm_used_bracket=" << (gm_res.used_bracket ? 1 : 0) << "\n"
                                   << "gm_shift=" << gm_res.shift_x << "," << gm_res.shift_y << "\n"
                                   << "gm_eff_ratio=" << gm_res.eff_exp_ratio << "\n"
                                   << "gm_max_stops=" << gm_res.max_stops << "\n"
                                   << "gm_mean_gain=" << gm_res.mean_gain << "\n";
                                mf.close();
                                hdr_dump_ms += ms_since(t_meta);
                                std::ostringstream ds;
                                ds << std::fixed << std::setprecision(3)
                                   << "dir=" << hdr_dump_dir.string()
                                   << " stem=" << hdr_dump_stem
                                   << " ev0=" << hdr_b.ev0_exposure_us << "us/ag" << hdr_b.ev0_analogue_gain
                                   << "/dg" << hdr_b.ev0_digital_gain
                                   << "/ct" << hdr_b.ev0_colour_temp
                                   << "/lux" << std::setprecision(1) << hdr_b.ev0_lux
                                   << " dark=" << hdr_b.dark_exposure_us << "us/ag" << std::setprecision(3) << hdr_b.dark_analogue_gain
                                   << "/dg" << hdr_b.dark_digital_gain
                                   << "/f" << hdr_b.bracket_frames
                                   << " stops_ag=" << hdr_b.actual_stops
                                   << " stops_tot=" << hdr_b.actual_stops_total
                                   << " eff_mid=" << hdr_diag.eff_ratio_mid_p50 << "(n=" << hdr_diag.mid_samples << ")"
                                   << " eff_hi=" << hdr_diag.eff_ratio_hi_p50 << "(n=" << hdr_diag.hi_samples << ")"
                                   << " clip250=" << std::setprecision(2) << hdr_diag.clipped_any250_pct << "%"
                                   << " dump_ms=" << std::setprecision(1) << hdr_dump_ms;
                                fb::log_event("HDR_DUMP", ds.str());
                            } catch (const std::exception &e) {
                                fb::log_event("HDR_DUMP", std::string("meta write failed: ") + e.what());
                            }
                        }
                        if (settings.ultra_hdr && ds_rect.valid()) {
                            const auto t_dt = steady_clock::now();
                            if (settings.date_stamp_hdr_glow) {
                                fb::inject_date_stamp_hdr_glow(gm_res, img.w, img.h,
                                                               ds_rect.core_mask.data(),
                                                               ds_rect.mask_x0, ds_rect.mask_y0,
                                                               ds_rect.mask_w, ds_rect.mask_h,
                                                               ds_rect.bg_luma);
                            } else if (!gm_res.gray.empty()) {
                                fb::suppress_gain_map_rect(gm_res, img.w, img.h,
                                                           ds_rect.x0, ds_rect.y0, ds_rect.x1, ds_rect.y1);
                            }
                            date_ms += ms_since(t_dt);
                        }
                        if (interactive_ritual) {
                            downsample_still_preview(img, 240u, 180u, review_rgb, review_w, review_h);
                        }
                        dev_stage.store(2, std::memory_order_relaxed);
                        if (primary.valid()) {
                            auto [jpeg, encode_ms] = primary.get();
                            jpg_res = fb::save_ultrahdr_jpeg_atomic(jpeg, gm_res, dest, 88);
                            jpg_res.encode_ms += encode_ms;
                        } else {
                            jpg_res = fb::save_jpeg_atomic(img, dest, 93);
                        }
                        file_on_disk_ms = ms_since(t_shutter);
                        // Review has its own thumbnail. Drop the 8MP RGB buffer
                        // before libcamera allocates preview buffers again.
                        saved_w = img.w;
                        saved_h = img.h;
                        img = {};
                        std::vector<uint8_t>().swap(gm_res.gray);
                        fb::reclaim_heap();
                        fb::log_event("CAPTURE_SAVED", "path=" + dest.string() +
                                      " file_ms=" + std::to_string(static_cast<int>(file_on_disk_ms)) +
                                      " next=resume_preview " + fb::proc_mem_str() + " | " + fb::mem_snapshot());
                    },
                    /*capture_hdr_bracket=*/settings.ultra_hdr);

                // Deterministically stop & join develop animation thread before touching display
                anim_stop.store(true, std::memory_order_relaxed);
                if (anim_thread.joinable()) anim_thread.join();

                ++shots_taken;
                t_last_shot = steady_clock::now();
                reset_preview_clocks();

                // 3. Advance mechanical 36-exposure film roll counter
                settings.roll_exp = std::min(fb::kRollCapacity, settings.roll_exp + 1);
                const bool roll_completed = (settings.roll_exp >= fb::kRollCapacity);
                mark_dirty();

                std::ostringstream msg;
                msg << "idx=" << shots_taken
                    << " path=" << dest.string()
                    << " filter=" << settings.filter
                    << " engine=" << used_engine
                    << " cf=" << settings.colour_fix
                    << " ev=" << fb::format_ev_value(settings.ev)
                    << " wb=" << fb::kWbModeShort[static_cast<size_t>(std::clamp(settings.wb_mode, 0, 5))]
                    << " wbs=" << settings.wb_shift_r << "," << settings.wb_shift_b
                    << " hdr=" << (settings.ultra_hdr ? "on" : "off")
                    << " hdr_brk=" << (gm_res.used_bracket ? 1 : 0)
                    << " hdr_shift=" << gm_res.shift_x << "," << gm_res.shift_y
                    << " hdr_rat=" << std::fixed << std::setprecision(2) << gm_res.eff_exp_ratio
                    << " hdr_stops=" << std::setprecision(2) << gm_res.max_stops
                    << " hdr_mean=" << std::setprecision(1) << gm_res.mean_gain
                    << " brk_ms=" << cap.hdr_bracket.bracket_ms
                    << " gm_ms=" << gm_ms
                    << " gm_bytes=" << jpg_res.gainmap_bytes
                    << " date=" << (settings.date_stamp ? "on" : "off")
                    << " date_hdr=" << (settings.date_stamp_hdr_glow ? "on" : "off")
                    << " roll=" << settings.roll_number << ":" << settings.roll_exp << "/36"
                    << " size=" << saved_w << "x" << saved_h
                    << " raw=" << cap.raw_w << "x" << cap.raw_h
                    << " bytes=" << jpg_res.bytes
                    << " stop_ms=" << std::fixed << std::setprecision(1) << cap.stop_preview_ms
                    << " cfg_ms=" << cap.config_still_ms
                    << " ae_ms=" << cap.ae_wait_ms
                    << " ae_frames=" << cap.ae_frames
                    << " exp_us=" << cap.exposure_us
                    << " gain=" << std::setprecision(2) << cap.analogue_gain
                    << " copy_ms=" << std::setprecision(1) << cap.copy_ms
                    << " glow_ms=" << film_res.glow_ms
                    << " film_ms=" << film_res.total_ms
                    << " cf_ms=" << cf_ms
                    << " date_ms=" << date_ms
                    << " enc_ms=" << jpg_res.encode_ms
                    << " parallel_jpeg=" << parallel_jpeg
                    << " write_ms=" << jpg_res.write_ms
                    << " file_ms=" << file_on_disk_ms
                    << " resume_ms=" << cap.resume_preview_ms
                    << " total_ms=" << cap.total_ms
                    << " " << fb::proc_mem_str()
                    << " | " << fb::mem_snapshot();
                fb::log_event("CAPTURE", msg.str());
                std::cout << "CAPTURE_OK " << msg.str() << "\n";

                char toast[64];
                if (lut_path) {
                    const char *etag = (used_engine.starts_with("gpu")) ? "GPU" : "CPU";
                    std::snprintf(toast, sizeof(toast), "SAVED %s%s %02d/36 [%s]",
                                  preset.label, settings.ultra_hdr ? " HDR" : "", settings.roll_exp, etag);
                } else {
                    std::snprintf(toast, sizeof(toast), "SAVED %s%s %02d/36",
                                  preset.label, settings.ultra_hdr ? " HDR" : "", settings.roll_exp);
                }
                set_status(toast, 3, false);

                // 4. 35mm film-advance wind sound + silky 10-frame sprocket slide -> seamless 35mm Quick Review!
                if (interactive_ritual && !review_rgb.empty()) {
                    sound_engine.play(fb::SoundId::FilmWind, settings.sound);
                    constexpr int kSlideFrames = 10;
                    for (int sf = 1; sf <= kSlideFrames; ++sf) {
                        const float st_frac = static_cast<float>(sf) / static_cast<float>(kSlideFrames);
                        fb::draw_film_advance_slide(canvas, settings, ui,
                                                    frozen_rgb.empty() ? nullptr : frozen_rgb.data(),
                                                    frozen_w, frozen_h, frozen_bgr,
                                                    review_rgb.data(), review_w, review_h, st_frac);
                        display->draw(canvas);
                        std::this_thread::sleep_for(milliseconds(19));
                    }

                    if (settings.quick_review && settings.quick_review_ms > 0) {
                        char badge[64];
                        std::snprintf(badge, sizeof(badge), "SAVED %s%s  EXP %02d/36%s",
                                      preset.label,
                                      settings.ultra_hdr ? " HDR" : "",
                                      settings.roll_exp,
                                      roll_completed ? "  ROLL FULL!" : (settings.date_stamp ? "  DATE" : ""));
                        review_badge = badge;
                        quick_review_active = true;
                        quick_review_until = steady_clock::now() + milliseconds(settings.quick_review_ms);
                        roll_rewind_pending = roll_completed;
                    } else if (roll_completed) {
                        start_roll_rewind();
                    }
                } else if (roll_completed) {
                    // Headless / automated run: wrap roll cleanly without blocking
                    settings.roll_exp = 0;
                    settings.roll_number = (settings.roll_number % 99) + 1;
                    mark_dirty();
                }
            } catch (const std::exception &e) {
                reset_preview_clocks();
                fb::log_event("ERR", std::string("capture failed: ") + e.what() + " | " + fb::mem_snapshot());
                std::cerr << "CAPTURE_ERR " << e.what() << "\n";
                set_status(std::string("ERR: ") + e.what(), 6, true);
                if (opt.shots > 0) {
                    ui.busy = false;
                    throw;
                }
            }
            ui.busy = false;
            if (live) wifi_server->finish_capture();
            sync_imu_active();
            fb::reclaim_heap();
            if (display && has_drawn_frame) draw_current_frame();
            drain_stale_keys();
        };

        // ----- Video H.264 + AAC Recording -----
        auto start_video_recording = [&]() -> bool {
            if (video_rec.active() || timelapse.active()) return false;
            const auto &vp = settings.video_preset();
            uint32_t rec_fps = (vp.w <= 640u) ? 24u : ((vp.w <= 1280u) ? 20u : 15u);
            uint32_t rec_br = (vp.w <= 640u) ? 2500000u : ((vp.w <= 1280u) ? 4000000u : 6000000u);

            if (got_first && period_cam_frames > 0) {
                active_preview_sec += duration<double>(steady_clock::now() - t_period).count();
            }

            ui.busy = true;
            set_status("STARTING VIDEO...", 5, false);
            if (display) draw_current_frame();
            sound_engine.suspend();

            try {
                uint32_t act_w = vp.w, act_h = vp.h;
                camera.start_video(vp.w, vp.h, settings.zoom, &act_w, &act_h);
                fb::VideoRecordConfig vcfg;
                vcfg.w = act_w;
                vcfg.h = act_h;
                vcfg.fps = rec_fps;
                vcfg.bitrate = rec_br;
                vcfg.enable_audio = settings.sound;
                vcfg.audio_device = opt.audio_device;

                std::string err;
                if (!video_rec.start(media_root, vcfg, &err)) {
                    camera.stop_video_and_resume_preview();
                    sound_engine.resume();
                    ui.busy = false;
                    reset_preview_clocks();
                    set_status("REC ERR: " + err, 5, true);
                    return false;
                }
                ui.busy = false;
                ui.recording = true;
                ui.rec_audio = video_rec.has_audio();
                ui.rec_sec = 0.0;
                video_preview_rgb.clear();
                reset_preview_clocks();
                set_status(video_rec.has_audio() ? "REC + MIC" : "REC (NO MIC)", 2, false);
                std::cout << "VIDEO_START " << act_w << "x" << act_h << "@" << rec_fps
                          << "fps audio=" << (video_rec.has_audio() ? video_rec.audio_device() : "off") << "\n";
                return true;
            } catch (const std::exception &e) {
                sound_engine.resume();
                ui.busy = false;
                reset_preview_clocks();
                fb::log_event("ERR", std::string("video start failed: ") + e.what());
                std::cerr << "VIDEO_ERR " << e.what() << "\n";
                set_status(std::string("REC ERR: ") + e.what(), 5, true);
                return false;
            }
        };

        auto stop_video_recording = [&]() -> bool {
            if (!video_rec.active()) return false;
            ui.busy = true;
            set_status("SAVING MP4...", 10, false);
            if (display) draw_current_frame();

            auto res = video_rec.stop();
            camera.stop_video_and_resume_preview();
            sound_engine.resume();
            ui.recording = false;
            ui.rec_audio = false;
            ui.rec_sec = 0.0;
            ui.busy = false;
            video_preview_rgb.clear();
            vframe.yuv420.clear();
            vframe.yuv420.shrink_to_fit();
            fb::reclaim_heap();
            reset_preview_clocks();

            if (res.ok) {
                char toast[48];
                std::snprintf(toast, sizeof(toast), "SAVED MP4 %.1fMB",
                              static_cast<double>(res.bytes) / (1024.0 * 1024.0));
                set_status(toast, 4, false);
                std::cout << "VIDEO_OK path=" << res.path.string()
                          << " bytes=" << res.bytes
                          << " frames_w=" << res.frames_written
                          << " frames_p=" << res.frames_pushed
                          << " dur_s=" << std::fixed << std::setprecision(2) << res.duration_s
                          << " flush_ms=" << std::setprecision(1) << res.flush_ms
                          << " audio=" << (res.has_audio ? res.audio_device : "off")
                          << " " << fb::proc_mem_str() << "\n";
            } else {
                set_status("VIDEO ERR: " + res.error, 5, true);
                std::cerr << "VIDEO_ERR " << res.error << "\n";
            }
            if (display) draw_current_frame();
            drain_stale_keys();
            return res.ok;
        };

        // ----- Timelapse -----
        auto start_timelapse = [&]() -> bool {
            if (video_rec.active() || timelapse.active()) return false;
            int intv_ms = (opt.lapse_interval_ms > 0)
                              ? opt.lapse_interval_ms
                              : (fb::kTimelapseIntervals[static_cast<size_t>(settings.timelapse_interval)] * 1000);
            std::string err;
            if (!timelapse.start(media_root, intv_ms, &err)) {
                set_status("LAPSE ERR: " + err, 4, true);
                return false;
            }
            ui.lapsing = true;
            ui.lapse_frames = 0;
            ui.lapse_next_sec = 0;
            t_lapse_start = steady_clock::now();
            set_status("TIMELAPSE STARTED", 2, false);
            std::cout << "LAPSE_START interval_ms=" << intv_ms << "\n";
            return true;
        };

        auto capture_timelapse_frame = [&]() {
            if (!timelapse.active()) return;
            const auto lut_path = find_lut_path(settings.filter);
            ui.busy = true;
            if (display) draw_current_frame();
            try {
                if (got_first && period_cam_frames > 0) {
                    active_preview_sec += duration<double>(steady_clock::now() - t_period).count();
                }
                bool saved_ok = false;
                std::string serr;
                // Capture 1280x960 from fast 1640x1232 binned sensor (h264_v4l2m2m native 16-aligned 4:3)
                (void)camera.capture_still(
                    1280, 960, settings.zoom, opt.ae_budget_ms,
                    [&](fb::RgbImage &img, const fb::HdrBracketData &) {
                        if (lut_path) {
                            (void)film_renderer.render_lut(
                                img, *lut_path, settings.colour_fix, settings.render,
                                /*halation=*/true, fb::kDefaultGrainStrength,
                                settings.wb_shift_r, settings.wb_shift_b);
                        } else if (settings.colour_fix > 0 || settings.wb_shift_r != 0 || settings.wb_shift_b != 0) {
                            (void)fb::apply_colour_fix_rgb(img, settings.colour_fix, 4,
                                                           settings.wb_shift_r, settings.wb_shift_b);
                        }
                        saved_ok = timelapse.add_frame(img, &serr);
                    },
                    /*capture_hdr_bracket=*/false);
                if (!saved_ok) {
                    set_status("LAPSE FRAME ERR", 3, true);
                    timelapse.mark_captured_now();
                } else {
                    ui.lapse_frames = timelapse.frames();
                }
            } catch (const std::exception &e) {
                fb::log_event("ERR", std::string("lapse frame failed: ") + e.what());
                set_status(std::string("LAPSE ERR: ") + e.what(), 4, true);
                timelapse.mark_captured_now();
            }
            ui.busy = false;
            fb::reclaim_heap();
            reset_preview_clocks();
            if (display) draw_current_frame();
        };

        auto stop_timelapse = [&]() -> bool {
            if (!timelapse.active()) return false;
            ui.busy = true;
            set_status("EXPORTING LAPSE MP4...", 15, false);
            if (display) draw_current_frame();

            auto res = timelapse.finish(15);
            ui.lapsing = false;
            ui.lapse_frames = 0;
            ui.lapse_next_sec = 0;
            ui.busy = false;
            fb::reclaim_heap();
            reset_preview_clocks();

            if (res.ok) {
                char toast[48];
                std::snprintf(toast, sizeof(toast), "LAPSE %uF SAVED", static_cast<unsigned>(res.frames));
                set_status(toast, 4, false);
                std::cout << "LAPSE_OK path=" << res.path.string()
                          << " frames=" << res.frames
                          << " bytes=" << res.bytes
                          << " enc_ms=" << std::fixed << std::setprecision(1) << res.encode_ms
                          << " " << fb::proc_mem_str() << "\n";
            } else {
                set_status("LAPSE ERR: " + res.error, 5, true);
                std::cerr << "LAPSE_ERR " << res.error << "\n";
            }
            if (display) draw_current_frame();
            drain_stale_keys();
            return res.ok;
        };

        // ----- Key Handler -----
        auto handle_key = [&](uint16_t code, int32_t value) {
            // Release of ESC cancels an in-progress long-press exit
            if (code == KEY_ESC && value == 0) {
                if (esc_hold_active) {
                    esc_hold_active = false;
                    set_status("HOLD ESC 3S TO EXIT (OR Q)", 2, false);
                    draw_current_frame();
                }
                return;
            }
            // Any non-ESC key press cancels an active ESC hold
            if (code != KEY_ESC && value == 1 && esc_hold_active) {
                esc_hold_active = false;
            }

            if (overlay == Overlay::Gallery && gallery) {
                auto act = gallery->handle_key(code, value);
                if (act == fb::GalleryAction::Back) {
                    close_gallery();
                } else if (act == fb::GalleryAction::OpenShare) {
                    open_wifi_share(/*from_gallery=*/true);
                } else {
                    draw_current_frame();
                }
                return;
            }

            // Cardputer Zero arrow keys require Fn (;/.,/); allow direct no-Fn keys everywhere!
            const bool is_nav = (code == KEY_UP || code == KEY_DOWN || code == KEY_LEFT || code == KEY_RIGHT ||
                                 code == KEY_SEMICOLON || code == KEY_DOT || code == KEY_COMMA || code == KEY_SLASH ||
                                 code == KEY_W || code == KEY_S || code == KEY_A || code == KEY_D ||
                                 code == KEY_4 || code == KEY_6);
            const bool is_ev_key = (code == KEY_O || code == KEY_P ||
                                    code == KEY_MINUS || code == KEY_EQUAL ||
                                    code == KEY_KPMINUS || code == KEY_KPPLUS);
            if (value != 1 &&
                !(value == 2 && (overlay == Overlay::LookPicker || overlay == Overlay::SettingsMenu || overlay == Overlay::Help) && is_nav) &&
                !(value == 2 && is_ev_key && (overlay == Overlay::None || overlay == Overlay::LiveView))) {
                return;
            }

            auto play_dial = [&]() {
                if (!opt.headless) sound_engine.play(fb::SoundId::DialTick, settings.sound);
            };

            // Instant dismiss for non-blocking Roll Rewind / Quick Review (never blocks fast shooting!)
            if (roll_rewind_active) {
                finish_roll_rewind();
                if (code == KEY_ESC || code == KEY_SPACE || code == KEY_ENTER) {
                    draw_current_frame();
                    return;
                }
            }
            if (quick_review_active) {
                quick_review_active = false;
                if (roll_rewind_pending) {
                    start_roll_rewind();
                    draw_current_frame();
                    return;
                }
                if (code == KEY_ESC || code == KEY_BACKSPACE) {
                    draw_current_frame();
                    return;
                }
            }

            // Reuse the normal preview controls below, including EV autorepeat.
            // Keep menus, mode changes and gallery transitions out of LIVE.
            const bool live_look = code == KEY_A || code == KEY_D || code == KEY_N ||
                                   code == KEY_LEFT || code == KEY_RIGHT || code == KEY_COMMA || code == KEY_SLASH;
            if (overlay == Overlay::LiveView && !is_ev_key && code != KEY_B && code != KEY_Z && !live_look) {
                if (code == KEY_ESC || code == KEY_W || code == KEY_L || code == KEY_Q) {
                    close_wifi_share();
                    if (code == KEY_Q) g_quit = 1;
                } else if (code == KEY_6 || code == KEY_ENTER || code == KEY_SPACE) {
                    do_capture_photo();
                }
                return;
            }
            if (overlay == Overlay::PairViewfinder) {
                if (code == KEY_ENTER || code == KEY_6 || code == KEY_SPACE) {
                    if (wifi_server) wifi_server->confirm_pairing();
                    draw_current_frame();
                } else if (code == KEY_ESC || code == KEY_W || code == KEY_BACKSPACE || code == KEY_Q) {
                    if (wifi_server) wifi_server->cancel_pairing();
                    close_wifi_share();
                    if (code == KEY_Q) g_quit = 1;
                }
                return;
            }
            if (overlay == Overlay::WifiShare) {
                if (code == KEY_L && !wifi_return_to_gallery && ui.mode == fb::Mode::Photo) {
                    camera.resume_preview();
                    reset_preview_clocks();
                    overlay = Overlay::LiveView;
                    wifi_server->enable_live(/*allow_direct=*/true);
                } else if (code == KEY_P && !wifi_return_to_gallery && ui.mode == fb::Mode::Photo) {
                    overlay = Overlay::PairViewfinder;
                    wifi_server->start_pairing();
                    t_last_overlay_draw = steady_clock::now() - seconds(1);
                    draw_current_frame();
                } else if (code == KEY_ESC || code == KEY_W || code == KEY_ENTER || code == KEY_BACKSPACE) {
                    close_wifi_share();
                } else if (code == KEY_Q) {
                    close_wifi_share();
                    g_quit = 1;
                }
                return;
            }

            // Lock dangerous transitions while recording or running timelapse (AGENTS.md §3.4)
            if (video_rec.active()) {
                if (code == KEY_6 || code == KEY_ENTER || code == KEY_SPACE || code == KEY_ESC) {
                    (void)stop_video_recording();
                } else if (code == KEY_Q) {
                    (void)stop_video_recording();
                    g_quit = 1;
                }
                return;
            }
            if (timelapse.active()) {
                if (code == KEY_6 || code == KEY_ENTER || code == KEY_SPACE || code == KEY_ESC) {
                    (void)stop_timelapse();
                } else if (code == KEY_Q) {
                    (void)stop_timelapse();
                    g_quit = 1;
                }
                return;
            }

            if (code == KEY_Q) {
                g_quit = 1;
                return;
            }
            if (code == KEY_ESC && overlay == Overlay::None) {
                if (!esc_hold_active) {
                    esc_hold_active = true;
                    esc_hold_start = steady_clock::now();
                    set_status("HOLD ESC 3S [..........]", 2, false);
                    draw_current_frame();
                }
                return;
            }
            if (overlay != Overlay::None && code == KEY_ESC) {
                if (overlay == Overlay::Help && help_return_to_settings) {
                    help_return_to_settings = false;
                    overlay = Overlay::SettingsMenu;
                    draw_current_frame();
                } else {
                    help_return_to_settings = false;
                    overlay = Overlay::None;
                }
                return;
            }

            if (overlay == Overlay::Help) {
                if (code == KEY_UP || code == KEY_SEMICOLON || code == KEY_W) {
                    help_sel = (help_sel + fb::kShortcutCount - 1u) % fb::kShortcutCount;
                    play_dial();
                    draw_current_frame();
                } else if (code == KEY_DOWN || code == KEY_DOT || code == KEY_S) {
                    help_sel = (help_sel + 1u) % fb::kShortcutCount;
                    play_dial();
                    draw_current_frame();
                } else if (code == KEY_LEFT || code == KEY_COMMA || code == KEY_A) {
                    help_sel = (help_sel >= 6u) ? (help_sel - 6u) : 0u;
                    play_dial();
                    draw_current_frame();
                } else if (code == KEY_RIGHT || code == KEY_SLASH || code == KEY_D) {
                    help_sel = std::min(fb::kShortcutCount - 1u, help_sel + 6u);
                    play_dial();
                    draw_current_frame();
                } else if (code == KEY_H || code == KEY_ENTER || code == KEY_BACKSPACE || code == KEY_SPACE) {
                    if (help_return_to_settings) {
                        help_return_to_settings = false;
                        overlay = Overlay::SettingsMenu;
                    } else {
                        overlay = Overlay::None;
                    }
                    play_dial();
                    draw_current_frame();
                }
                return;
            }

            if (overlay == Overlay::LookPicker) {
                if (code == KEY_UP || code == KEY_SEMICOLON || code == KEY_W ||
                    code == KEY_COMMA || code == KEY_A || code == KEY_4) {
                    look_sel = (look_sel + filters.size() - 1) % filters.size();
                    play_dial();
                    draw_current_frame();
                } else if (code == KEY_DOWN || code == KEY_DOT || code == KEY_S ||
                           code == KEY_SLASH || code == KEY_D || code == KEY_6) {
                    look_sel = (look_sel + 1) % filters.size();
                    play_dial();
                    draw_current_frame();
                } else if (code == KEY_LEFT) {
                    look_sel = (look_sel + filters.size() - std::min<size_t>(7, filters.size())) % filters.size();
                    play_dial();
                    draw_current_frame();
                } else if (code == KEY_RIGHT) {
                    look_sel = (look_sel + std::min<size_t>(7, filters.size())) % filters.size();
                    play_dial();
                    draw_current_frame();
                } else if (code == KEY_ENTER || code == KEY_SPACE) {
                    settings.filter = filters[look_sel];
                    mark_dirty();
                    play_dial();
                    overlay = Overlay::None;
                    set_status("LOOK: " + fb::format_filter_label(settings.filter), 2, false);
                } else if (code == KEY_L || code == KEY_5 || code == KEY_BACKSPACE) {
                    overlay = Overlay::None;
                }
                return;
            }

            if (overlay == Overlay::ModeMenu) {
                static constexpr std::array<size_t, 3> kModes{0, 2, 3};
                auto cur_m = std::find(kModes.begin(), kModes.end(), mode_sel);
                size_t mi = (cur_m != kModes.end()) ? static_cast<size_t>(cur_m - kModes.begin()) : 0u;
                if (code == KEY_UP || code == KEY_SEMICOLON || code == KEY_W || code == KEY_COMMA) {
                    mode_sel = kModes[(mi + kModes.size() - 1u) % kModes.size()];
                    play_dial();
                } else if (code == KEY_DOWN || code == KEY_DOT || code == KEY_S || code == KEY_SLASH) {
                    mode_sel = kModes[(mi + 1u) % kModes.size()];
                    play_dial();
                } else if (code == KEY_1) { ui.mode = fb::Mode::Photo; play_dial(); overlay = Overlay::None; }
                else if (code == KEY_3) { ui.mode = fb::Mode::Video; play_dial(); overlay = Overlay::None; }
                else if (code == KEY_4) { ui.mode = fb::Mode::Timelapse; play_dial(); overlay = Overlay::None; }
                else if (code == KEY_ENTER || code == KEY_6) {
                    ui.mode = static_cast<fb::Mode>(mode_sel);
                    play_dial();
                    overlay = Overlay::None;
                } else if (code == KEY_0) {
                    overlay = Overlay::None;
                }
                return;
            }

            if (overlay == Overlay::SettingsMenu) {
                auto step_setting = [&](int dir) {
                    switch (settings_sel) {
                        case fb::kSetUltraHdr:  // ULTRA HDR (ISO 21496-1) ON/OFF
                            settings.ultra_hdr = !settings.ultra_hdr;
                            break;
                        case fb::kSetEvComp: {  // EV COMP (-2.0 .. +2.0 EV in 1/3 EV steps)
                            const auto &ch = fb::kEvChoices;
                            const size_t idx = fb::nearest_ev_index(settings.ev);
                            const int next = std::clamp(static_cast<int>(idx) + (dir > 0 ? 1 : -1),
                                                        0, static_cast<int>(ch.size()) - 1);
                            settings.ev = ch[static_cast<size_t>(next)];
                            camera.set_exposure_wb(settings.ev, settings.wb_mode);
                            break;
                        }
                        case fb::kSetWhiteBal: {  // WHITE BAL (AUTO / DAYLIGHT / CLOUDY / TUNGSTEN / FLUOR / INDOOR)
                            int n = static_cast<int>(fb::kWbModeNames.size());
                            settings.wb_mode = (settings.wb_mode + n + (dir > 0 ? 1 : -1)) % n;
                            camera.set_exposure_wb(settings.ev, settings.wb_mode);
                            break;
                        }
                        case fb::kSetWbShiftR:  // WB SHIFT R (-4..+4)
                            settings.wb_shift_r = std::clamp(settings.wb_shift_r + (dir > 0 ? 1 : -1),
                                                             fb::kWbShiftMin, fb::kWbShiftMax);
                            break;
                        case fb::kSetWbShiftB:  // WB SHIFT B (-4..+4)
                            settings.wb_shift_b = std::clamp(settings.wb_shift_b + (dir > 0 ? 1 : -1),
                                                             fb::kWbShiftMin, fb::kWbShiftMax);
                            break;
                        case fb::kSetQuickReview:  // QUICK REVIEW ON/OFF
                            settings.quick_review = !settings.quick_review;
                            break;
                        case fb::kSetReviewTime: {  // REVIEW TIME (0.5S .. 3.0S)
                            const auto &ch = fb::kQuickReviewMsChoices;
                            auto it = std::find(ch.begin(), ch.end(), settings.quick_review_ms);
                            size_t idx = (it != ch.end()) ? static_cast<size_t>(it - ch.begin()) : 1u;
                            idx = (idx + ch.size() + static_cast<size_t>(dir > 0 ? 1 : -1)) % ch.size();
                            settings.quick_review_ms = ch[idx];
                            if (!settings.quick_review) settings.quick_review = true;
                            break;
                        }
                        case fb::kSetQuartzDate:  // QUARTZ DATE ON/OFF
                            settings.date_stamp = !settings.date_stamp;
                            break;
                        case fb::kSetDateHdrGlow:  // DATE HDR GLOW ON/OFF (let Quartz Date emit OLED HDR glow)
                            settings.date_stamp_hdr_glow = !settings.date_stamp_hdr_glow;
                            break;
                        case fb::kSetViewFraming:  // VIEW FRAMING (4:3 FULL FOV vs WIDE FILL)
                            settings.view_framing = (settings.view_framing == "wide") ? "full43" : "wide";
                            camera.set_full43_preview(settings.view_framing != "wide");
                            reset_preview_clocks();
                            break;
                        case fb::kSetSound:  // X100 SOUND ON/MUTE
                            settings.sound = !settings.sound;
                            sound_engine.set_enabled(settings.sound);
                            break;
                        case fb::kSetSkyFix: {  // SKY FIX (0..3)
                            int n = static_cast<int>(fb::kColourFixSkyLift.size());
                            settings.colour_fix = (settings.colour_fix + n + (dir > 0 ? 1 : -1)) % n;
                            break;
                        }
                        case fb::kSetRender: {  // RENDER ENGINE (auto / gpu / cpu)
                            static constexpr std::array<const char *, 3> kEng{"auto", "gpu", "cpu"};
                            size_t idx = (settings.render == "gpu") ? 1u : ((settings.render == "cpu") ? 2u : 0u);
                            idx = (idx + kEng.size() + static_cast<size_t>(dir > 0 ? 1 : -1)) % kEng.size();
                            settings.render = kEng[idx];
                            break;
                        }
                        case fb::kSetUiLayout:  // UI LAYOUT (sublcd / ovf)
                            settings.ui_view = (settings.ui_view == "ovf") ? "sublcd" : "ovf";
                            settings.clean_ui = (settings.ui_view == "ovf");
                            break;
                        case fb::kSetLevelGuide:  // LEVEL GUIDE (ON/OFF; NO IMU if sensor absent)
                            if (!imu.available()) {
                                play_dial();
                                draw_current_frame();
                                return;
                            }
                            settings.level_guide = !settings.level_guide;
                            sync_imu_active();
                            break;
                        case fb::kSetNewRoll:  // FILM ROLL -> load fresh 36-exp roll
                            settings.roll_exp = 0;
                            settings.roll_number = (settings.roll_number % 99) + 1;
                            if (!opt.headless) sound_engine.play(fb::SoundId::FilmWind, settings.sound);
                            break;
                        case fb::kSetKeyShortcuts:  // KEY SHORTCUTS -> open full scrollable reference page
                            help_sel = 0;
                            help_return_to_settings = true;
                            overlay = Overlay::Help;
                            play_dial();
                            draw_current_frame();
                            return;
                        default:
                            break;
                    }
                    mark_dirty();
                    if (settings_sel != fb::kSetNewRoll && (settings_sel != fb::kSetSound || settings.sound)) {
                        play_dial();
                    }
                    draw_current_frame();
                };

                if (code == KEY_UP || code == KEY_SEMICOLON || code == KEY_W) {
                    settings_sel = (settings_sel + fb::kSettingsItemCount - 1u) % fb::kSettingsItemCount;
                    play_dial();
                    draw_current_frame();
                } else if (code == KEY_DOWN || code == KEY_DOT) {
                    settings_sel = (settings_sel + 1u) % fb::kSettingsItemCount;
                    play_dial();
                    draw_current_frame();
                } else if (code == KEY_LEFT || code == KEY_COMMA || code == KEY_A) {
                    step_setting(-1);
                } else if (code == KEY_RIGHT || code == KEY_SLASH || code == KEY_D ||
                           code == KEY_ENTER || code == KEY_SPACE || code == KEY_6) {
                    step_setting(+1);
                } else if (code == KEY_S || code == KEY_BACKSPACE) {
                    overlay = Overlay::None;
                    draw_current_frame();
                }
                return;
            }

            // Live viewfinder keys
            switch (code) {
                case KEY_1: ui.mode = fb::Mode::Photo; play_dial(); set_status("MODE: PHOTO", 2); break;
                case KEY_2: ui.mode = fb::Mode::Gif; play_dial(); set_status("USE 1 PHOTO / 3 VIDEO", 2); break;
                case KEY_3: ui.mode = fb::Mode::Video; play_dial(); set_status("MODE: VIDEO H264+AAC", 2); break;
                case KEY_4: ui.mode = fb::Mode::Timelapse; play_dial(); set_status("MODE: TIMELAPSE", 2); break;
                case KEY_0:
                    mode_sel = static_cast<size_t>(ui.mode);
                    play_dial();
                    overlay = Overlay::ModeMenu;
                    break;
                case KEY_S:
                    play_dial();
                    overlay = Overlay::SettingsMenu;
                    draw_current_frame();
                    break;
                case KEY_H:
                    help_sel = 0;
                    help_return_to_settings = false;
                    play_dial();
                    overlay = Overlay::Help;
                    draw_current_frame();
                    break;
                case KEY_5:
                case KEY_L: {
                    auto it = std::find(filters.begin(), filters.end(), settings.filter);
                    look_sel = (it != filters.end()) ? static_cast<size_t>(it - filters.begin()) : 0;
                    play_dial();
                    overlay = Overlay::LookPicker;
                    break;
                }
                case KEY_N:
                    settings.filter = "NORMAL";
                    if (overlay == Overlay::LiveView) wifi_server->show_notice("NORMAL");
                    mark_dirty();
                    play_dial();
                    set_status("LOOK: NORMAL", 2);
                    break;
                case KEY_I:
                    settings.date_stamp = !settings.date_stamp;
                    mark_dirty();
                    play_dial();
                    set_status(settings.date_stamp ? "QUARTZ DATE STAMP: ON" : "QUARTZ DATE STAMP: OFF", 2);
                    break;
                case KEY_O:
                case KEY_P:
                case KEY_MINUS:
                case KEY_EQUAL:
                case KEY_KPMINUS:
                case KEY_KPPLUS: {
                    const auto &ch = fb::kEvChoices;
                    const size_t idx = fb::nearest_ev_index(settings.ev);
                    const bool inc = (code == KEY_P || code == KEY_EQUAL || code == KEY_KPPLUS);
                    const size_t next = static_cast<size_t>(
                        std::clamp(static_cast<int>(idx) + (inc ? 1 : -1),
                                   0, static_cast<int>(ch.size()) - 1));
                    if (next != idx) {
                        settings.ev = ch[next];
                        camera.set_exposure_wb(settings.ev, settings.wb_mode);
                        mark_dirty();
                        play_dial();
                    }
                    set_status("EV COMP: " + fb::format_ev_value(settings.ev) + " EV", 2);
                    if (overlay == Overlay::LiveView)
                        wifi_server->show_notice("EV " + fb::format_ev_value(settings.ev));
                    break;
                }
                case KEY_B: {
                    settings.wb_mode = (settings.wb_mode + 1) % static_cast<int>(fb::kWbModeNames.size());
                    camera.set_exposure_wb(settings.ev, settings.wb_mode);
                    mark_dirty();
                    play_dial();
                    set_status(std::string("WHITE BAL: ") +
                                   fb::kWbModeNames[static_cast<size_t>(settings.wb_mode)],
                               2);
                    if (overlay == Overlay::LiveView)
                        wifi_server->show_notice(std::string("WB ") + fb::kWbModeNames[settings.wb_mode]);
                    break;
                }
                case KEY_U:
                    settings.ultra_hdr = !settings.ultra_hdr;
                    mark_dirty();
                    play_dial();
                    set_status(settings.ultra_hdr ? "ULTRA HDR: ON (ISO 21496-1)" : "ULTRA HDR: OFF (SDR)", 2);
                    break;
                case KEY_6:
                case KEY_ENTER:
                case KEY_SPACE:
                    if (ui.mode == fb::Mode::Photo) {
                        do_capture_photo();
                    } else if (ui.mode == fb::Mode::Video) {
                        (void)start_video_recording();
                    } else if (ui.mode == fb::Mode::Timelapse) {
                        (void)start_timelapse();
                    } else {
                        set_status("SWITCH TO 1/3/4 MODE", 2);
                    }
                    break;
                case KEY_7:
                    if (ui.mode == fb::Mode::Video) {
                        settings.video = (settings.video + 1) % static_cast<int>(fb::kVideos.size());
                        mark_dirty();
                        play_dial();
                        set_status(std::string("VIDEO: ") + settings.video_preset().label, 2);
                    } else if (ui.mode == fb::Mode::Timelapse) {
                        settings.timelapse_interval =
                            (settings.timelapse_interval + 1) % static_cast<int>(fb::kTimelapseIntervals.size());
                        mark_dirty();
                        play_dial();
                        set_status("INTERVAL: " +
                                       std::to_string(fb::kTimelapseIntervals[static_cast<size_t>(settings.timelapse_interval)]) + "S",
                                   2);
                    } else {
                        settings.resolution = (settings.resolution + 1) % static_cast<int>(fb::kResolutions.size());
                        mark_dirty();
                        play_dial();
                        set_status(std::string("SIZE: ") + settings.res_preset().label, 2);
                    }
                    break;
                case KEY_8:
                    settings.sound = !settings.sound;
                    sound_engine.set_enabled(settings.sound);
                    mark_dirty();
                    if (settings.sound) play_dial();
                    set_status(settings.sound ? "SOUND / MIC ON" : "SOUND / MIC MUTED", 2);
                    break;
                case KEY_9:
                case KEY_G:
                    open_gallery();
                    break;
                case KEY_W:
                    open_wifi_share(/*from_gallery=*/false);
                    break;
                case KEY_Z: {
                    auto it = std::find_if(fb::kZoomChoices.begin(), fb::kZoomChoices.end(),
                                           [&](double z) { return std::abs(z - settings.zoom) < 1e-4; });
                    size_t idx = (it != fb::kZoomChoices.end())
                                     ? static_cast<size_t>(it - fb::kZoomChoices.begin())
                                     : 0;
                    settings.zoom = fb::kZoomChoices[(idx + 1) % fb::kZoomChoices.size()];
                    camera.set_zoom(settings.zoom);
                    mark_dirty();
                    play_dial();
                    char zb[24];
                    std::snprintf(zb, sizeof(zb), "ZOOM %gX", settings.zoom);
                    if (overlay == Overlay::LiveView) wifi_server->show_notice(zb);
                    set_status(zb, 2);
                    break;
                }
                case KEY_T:
                    settings.ui_view = (settings.ui_view == "ovf") ? "sublcd" : "ovf";
                    settings.clean_ui = (settings.ui_view == "ovf");
                    mark_dirty();
                    play_dial();
                    set_status(settings.ui_view == "ovf" ? "VIEW: FULL OVF" : "VIEW: X-PRO3 SUB-LCD", 2);
                    break;
                case KEY_V:
                    if (!imu.available()) {
                        play_dial();
                        set_status("NO IMU SENSOR", 2, true);
                    } else {
                        settings.level_guide = !settings.level_guide;
                        mark_dirty();
                        play_dial();
                        sync_imu_active();
                        set_status(settings.level_guide ? "LEVEL GUIDE: ON" : "LEVEL GUIDE: OFF", 2);
                    }
                    break;
                case KEY_C: {
                    settings.colour_fix = (settings.colour_fix + 1) % static_cast<int>(fb::kColourFixSkyLift.size());
                    mark_dirty();
                    play_dial();
                    static constexpr const char *kCfNames[] = {"OFF", "LOW", "MED", "HIGH"};
                    set_status(std::string("COLOUR FIX: ") + kCfNames[settings.colour_fix], 2);
                    break;
                }
                case KEY_E: {
                    if (settings.render == "auto") settings.render = "gpu";
                    else if (settings.render == "gpu") settings.render = "cpu";
                    else settings.render = "auto";
                    mark_dirty();
                    play_dial();
                    std::string up = settings.render;
                    for (char &c : up) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                    set_status("RENDER ENGINE: " + up, 2);
                    break;
                }
                case KEY_LEFT:
                case KEY_COMMA:
                case KEY_A:
                case KEY_RIGHT:
                case KEY_SLASH:
                case KEY_D: {
                    if (!filters.empty()) {
                        auto it = std::find(filters.begin(), filters.end(), settings.filter);
                        size_t idx = (it != filters.end()) ? static_cast<size_t>(it - filters.begin()) : 0;
                        bool prev = (code == KEY_LEFT || code == KEY_COMMA || code == KEY_A);
                        idx = prev ? (idx + filters.size() - 1) % filters.size()
                                   : (idx + 1) % filters.size();
                        settings.filter = filters[idx];
                        mark_dirty();
                        play_dial();
                        set_status("LOOK: " + fb::format_filter_label(settings.filter), 2);
                        if (overlay == Overlay::LiveView)
                            wifi_server->show_notice(fb::format_filter_label(settings.filter));
                    }
                    break;
                }
                case KEY_R:
                    settings.rotation = (settings.rotation == 180) ? 0 : 180;
                    camera.set_rotation(settings.rotation);
                    imu.set_rotation(settings.rotation);
                    mark_dirty();
                    play_dial();
                    set_status("ROTATE " + std::to_string(settings.rotation), 2);
                    break;
                default:
                    break;
            }
        };

        auto next_network_check = steady_clock::now();
        // 4. Main viewfinder / recording / gallery loop.
        while (!g_quit) {
            sound_engine.reap();
            flush_settings(false);

            const auto now_t = steady_clock::now();
            if (esc_hold_active) {
                if (overlay != Overlay::None || video_rec.active() || timelapse.active()) {
                    esc_hold_active = false;
                } else {
                    const double held_ms = duration<double, std::milli>(now_t - esc_hold_start).count();
                    if (held_ms >= static_cast<double>(kEscHoldExitMs)) {
                        esc_hold_active = false;
                        if (!opt.headless) sound_engine.play(fb::SoundId::DialTick, settings.sound);
                        g_quit = 1;
                        break;
                    }
                    const int rem_s = std::max(1, static_cast<int>(std::ceil((kEscHoldExitMs - held_ms) / 1000.0)));
                    const int filled = std::clamp(static_cast<int>(held_ms * 10.0 / kEscHoldExitMs), 0, 10);
                    std::string bar = "HOLD ESC " + std::to_string(rem_s) + "S [";
                    bar.append(static_cast<size_t>(filled), '#');
                    bar.append(static_cast<size_t>(10 - filled), '.');
                    bar.push_back(']');
                    ui.status = std::move(bar);
                    ui.status_error = false;
                    status_until = now_t + milliseconds(250);
                }
            }
            if (ui.status != "READY" && now_t >= status_until) {
                ui.status = "READY";
                ui.status_error = false;
            }
            if (quick_review_active && now_t >= quick_review_until) {
                quick_review_active = false;
                if (roll_rewind_pending) {
                    start_roll_rewind();
                }
                if (display) draw_current_frame();
            }
            if (roll_rewind_active && now_t - roll_rewind_start >= milliseconds(1450)) {
                finish_roll_rewind();
                if (display) draw_current_frame();
            }

            if (got_first && opt.seconds > 0 && now_t - t_first >= seconds(opt.seconds)) {
                break;
            }
            if (got_first && opt.shots > 0 && shots_taken >= opt.shots && opt.seconds == 0 &&
                now_t - t_last_shot >= milliseconds(600)) {
                break;
            }
            if (auto_rec_done && opt.seconds == 0 && now_t - t_auto_task_done >= milliseconds(1500)) {
                break;
            }
            if (auto_lapse_done && opt.seconds == 0 && now_t - t_auto_task_done >= milliseconds(1000)) {
                break;
            }

            // Drain evdev input
            if (kb.fd) {
                input_event ev{};
                while (::read(kb.fd.n, &ev, sizeof(ev)) == static_cast<ssize_t>(sizeof(ev))) {
                    if (ev.type == EV_KEY) {
                        handle_key(ev.code, ev.value);
                        if (g_quit) break;
                    }
                }
                if (g_quit) break;
            }

            if (wifi_server && now_t >= next_network_check) {
                wifi_server->refresh_network();
                const bool settling = (overlay == Overlay::LiveView) &&
                                      (wifi_server->host_port().starts_with("127.0.0.1:") ||
                                       wifi_server->host_port().starts_with("10.77.54."));
                next_network_check = now_t + milliseconds(settling ? 400 : 2000);
            }
            if (overlay == Overlay::LiveView && wifi_server && !ui.busy &&
                !video_rec.active() && !timelapse.active() && wifi_server->capture_requested()) {
                do_capture_photo(/*remote=*/true);
            }

            // Paused-camera overlays: Gallery, Wi-Fi QR Share, or StickS3 Wireless Pairing
            if (overlay == Overlay::Gallery || overlay == Overlay::WifiShare ||
                overlay == Overlay::PairViewfinder) {
                t_last_frame = steady_clock::now();
                if (overlay == Overlay::Gallery && gallery) {
                    gallery->tick();
                    if (display && now_t - t_last_overlay_draw >= milliseconds(40)) {
                        t_last_overlay_draw = now_t;
                        draw_current_frame();
                    }
                } else if (overlay == Overlay::PairViewfinder && wifi_server) {
                    wifi_server->poll_pairing();
                    if (wifi_server->pair_ready_for_live()) {
                        camera.resume_preview();
                        reset_preview_clocks();
                        overlay = Overlay::LiveView;
                        wifi_server->enable_live(/*allow_direct=*/true);
                        set_status("STICKS3 PAIRED - LIVE", 3);
                        draw_current_frame();
                        continue;
                    }
                    if (display && now_t - t_last_overlay_draw >= milliseconds(120)) {
                        t_last_overlay_draw = now_t;
                        draw_current_frame();
                    }
                } else if (overlay == Overlay::WifiShare && display &&
                           now_t - t_last_overlay_draw >= milliseconds(150)) {
                    t_last_overlay_draw = now_t;
                    draw_current_frame();
                }
                std::this_thread::sleep_for(milliseconds(8));
                continue;
            }

            // Active H.264 + AAC video recording loop
            if (video_rec.active()) {
                if (video_rec.failed()) {
                    bool ok = stop_video_recording();
                    if (opt.record_seconds > 0) {
                        auto_rec_done = true;
                        auto_rec_ok = ok;
                        t_auto_task_done = steady_clock::now();
                    }
                    continue;
                }
                if (opt.record_seconds > 0 && video_rec.elapsed_sec() >= static_cast<double>(opt.record_seconds)) {
                    auto_rec_ok = stop_video_recording();
                    auto_rec_done = true;
                    t_auto_task_done = steady_clock::now();
                    continue;
                }
                if (camera.poll_video_yuv(vframe)) {
                    const auto ft = steady_clock::now();
                    t_last_frame = ft;
                    video_rec.push_frame(vframe.yuv420);
                    ui.rec_sec = video_rec.elapsed_sec();
                    if (display && ft >= t_next_draw) {
                        t_next_draw = ft + milliseconds(80);  // ~12.5fps live HUD while recording (lean CPU)
                        fb::yuv420_to_preview_rgb(vframe.yuv420.data(), vframe.w, vframe.h,
                                                  canvas.w, canvas.h, video_preview_rgb);
                        draw_current_frame();
                    }
                } else {
                    if (steady_clock::now() - t_last_frame > seconds(8)) {
                        fb::log_event("ERR", "NO_VIDEO_FRAMES for 8s | " + fb::mem_snapshot());
                        (void)stop_video_recording();
                        exit_code = 2;
                        break;
                    }
                    std::this_thread::sleep_for(milliseconds(3));
                }
                continue;
            }

            // Normal / Timelapse 25fps viewfinder poll
            if (camera.poll_preview(frame)) {
                const auto frame_t = steady_clock::now();
                t_last_frame = frame_t;
                if (!got_first) {
                    got_first = true;
                    t_first = frame_t;
                    t_period = frame_t;
                    t_last_shot = frame_t;
                    first_frame_ms = ms_since(t_launch);
                    std::ostringstream fm;
                    fm << "first_frame_ms=" << std::fixed << std::setprecision(1) << first_frame_ms
                       << " size=" << frame.w << "x" << frame.h
                       << " " << fb::proc_mem_str()
                       << " | " << fb::mem_snapshot();
                    fb::log_event("STREAM", fm.str());
                    std::cout << "FIRST_FRAME_MS " << std::fixed << std::setprecision(1) << first_frame_ms << "\n";
                    (void)ensure_preview_lut(settings.filter);
                }

                period_cam_frames += frame.received;
                period_dropped += frame.dropped;
                total_cam_frames += frame.received;
                total_dropped += frame.dropped;

                if (timelapse.active()) {
                    ui.lapse_frames = timelapse.frames();
                    ui.lapse_next_sec = (timelapse.next_due_ms() + 999) / 1000;
                }

                // Phase-accumulating display pacing to settings.preview_fps (default 25fps)
                const int target_fps = std::clamp(settings.preview_fps, 5, 60);
                const auto draw_interval = microseconds(1000000 / target_fps);
                if (frame_t >= t_next_draw) {
                    t_next_draw += draw_interval;
                    if (t_next_draw + draw_interval < frame_t) {
                        t_next_draw = frame_t;
                    }
                    has_drawn_frame = true;
                    ++period_draw_frames;
                    ++total_draw_frames;
                    if (display) draw_current_frame();
                }

                // Automated QA hooks
                if (opt.shots > 0 && shots_taken < opt.shots &&
                    frame_t - t_last_shot >= milliseconds(1200)) {
                    do_capture_photo();
                }
                if (opt.record_seconds > 0 && !auto_rec_started &&
                    frame_t - t_first >= milliseconds(600)) {
                    auto_rec_started = true;
                    if (!start_video_recording()) {
                        auto_rec_done = true;
                        auto_rec_ok = false;
                        exit_code = 2;
                        break;
                    }
                    continue;
                }
                if (opt.lapse_seconds > 0 && !auto_lapse_started &&
                    frame_t - t_first >= milliseconds(400)) {
                    auto_lapse_started = true;
                    if (!start_timelapse()) {
                        auto_lapse_done = true;
                        auto_lapse_ok = false;
                        exit_code = 2;
                        break;
                    }
                }

                // Active timelapse scheduler
                if (timelapse.active()) {
                    if (opt.lapse_seconds > 0 &&
                        duration<double>(steady_clock::now() - t_lapse_start).count() >=
                            static_cast<double>(opt.lapse_seconds) &&
                        timelapse.frames() >= 2) {
                        auto_lapse_ok = stop_timelapse();
                        auto_lapse_done = true;
                        t_auto_task_done = steady_clock::now();
                        continue;
                    }
                    if (timelapse.due_now()) {
                        capture_timelapse_frame();
                        continue;
                    }
                }

                // Periodic 2s FPS telemetry
                const double period_s = duration<double>(steady_clock::now() - t_period).count();
                if (period_s >= 2.0) {
                    const double cam_fps = static_cast<double>(period_cam_frames) / period_s;
                    const double disp_fps = static_cast<double>(period_draw_frames) / period_s;
                    ui.fps = disp_fps;
                    active_preview_sec += period_s;

                    std::ostringstream ps;
                    ps << "cam_fps=" << std::fixed << std::setprecision(1) << cam_fps
                       << " display_fps=" << disp_fps
                       << " dropped=" << period_dropped
                       << " total=" << total_cam_frames
                       << " " << fb::proc_mem_str()
                       << " | " << fb::mem_snapshot();
                    fb::log_event("STREAM", ps.str());
                    std::cout << "FPS " << std::fixed << std::setprecision(1) << cam_fps
                              << " DISPLAY_FPS " << disp_fps
                              << " DROPPED " << period_dropped
                              << " TOTAL " << total_cam_frames << "\n";

                    t_period = steady_clock::now();
                    period_cam_frames = 0;
                    period_draw_frames = 0;
                    period_dropped = 0;
                }
            } else {
                if (steady_clock::now() - t_last_frame > seconds(8)) {
                    fb::log_event("ERR", "NO_FRAMES for 8s | " + fb::mem_snapshot());
                    std::cerr << "NO_FRAMES for 8 seconds\n";
                    exit_code = 2;
                    break;
                }
                const auto idle_t = steady_clock::now();
                // LIVE already draws on preview frames. An idle redraw would grade,
                // copy and publish the same pixels again as a new camera frame.
                if (display && overlay != Overlay::None && overlay != Overlay::LiveView &&
                    idle_t - t_last_overlay_draw >= milliseconds(50)) {
                    t_last_overlay_draw = idle_t;
                    draw_current_frame();
                }
                std::this_thread::sleep_for(milliseconds(3));
            }
        }

        // Clean shutdown of any active recording/timelapse/server/gallery
        if (video_rec.active()) (void)stop_video_recording();
        if (timelapse.active()) (void)stop_timelapse();
        if (wifi_server) { wifi_server->stop(); wifi_server.reset(); }
        gallery.reset();

        if (got_first && period_cam_frames > 0) {
            active_preview_sec += duration<double>(steady_clock::now() - t_period).count();
        }

        flush_settings(true);
        imu.stop();
        sound_engine.shutdown();
        film_renderer.shutdown();
        camera.shutdown();
        if (display) {
            canvas.clear(0);
            display->draw(canvas);
        }
        desktop_guard.resume();
        sound_engine.reap();

        const double avg_cam_fps = (active_preview_sec > 0.1)
                                       ? (static_cast<double>(total_cam_frames) / active_preview_sec)
                                       : 0.0;
        const double avg_disp_fps = (active_preview_sec > 0.1)
                                        ? (static_cast<double>(total_draw_frames) / active_preview_sec)
                                        : 0.0;
        const int peak_rss = fb::proc_peak_rss_mb();

        std::ostringstream ex;
        ex << "first_frame_ms=" << std::fixed << std::setprecision(1) << first_frame_ms
           << " avg_cam_fps=" << avg_cam_fps
           << " avg_disp_fps=" << avg_disp_fps
           << " total_frames=" << total_cam_frames
           << " shots=" << shots_taken
           << " peak_rss_mb=" << peak_rss
           << " | " << fb::mem_snapshot();
        fb::log_event("EXIT", ex.str());
        std::cout << "SUMMARY " << ex.str() << "\n";

        if (exit_code == 0) {
            if (!got_first || shots_taken < opt.shots) exit_code = 2;
            if (opt.record_seconds > 0 && !auto_rec_ok) exit_code = 2;
            if (opt.lapse_seconds > 0 && !auto_lapse_ok) exit_code = 2;
        }
        return exit_code;
    } catch (const std::exception &e) {
        fb::log_event("ERR", std::string("fatal: ") + e.what() + " | " + fb::mem_snapshot());
        std::cerr << "ERROR " << e.what() << "\n";
        return 1;
    }
}
