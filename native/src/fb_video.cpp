#include "fb_video.hpp"
#include "fb_jpeg.hpp"
#include "fb_log.hpp"

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <map>
#include <sstream>
#include <system_error>

extern char **environ;

namespace fb {

using namespace std::chrono;
namespace fs = std::filesystem;

namespace {

std::string trim_copy(const std::string &s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

bool write_all_fd(int fd, const uint8_t *data, size_t len) noexcept {
    size_t off = 0;
    while (off < len) {
        ssize_t n = ::write(fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

int run_subprocess_sync(const std::vector<std::string> &args) {
    if (args.empty()) return -1;
    std::vector<char *> argv;
    argv.reserve(args.size() + 1);
    for (const auto &a : args) argv.push_back(const_cast<char *>(a.c_str()));
    argv.push_back(nullptr);

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    pid_t pid = -1;
    int rc = ::posix_spawnp(&pid, argv[0], &fa, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0 || pid <= 0) return -1;

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -1;
}

}  // namespace

std::string detect_alsa_capture_device() {
    if (const char *env = std::getenv("FILMBOX_AUDIO_DEVICE"); env != nullptr) {
        std::string v = trim_copy(env);
        if (v.empty() || v == "none" || v == "off" || v == "0") return "";
        return v;
    }

    // Parse /proc/asound/cards -> map card_index -> card_id (e.g. 1 -> "ES8389Audio")
    std::map<int, std::string> card_ids;
    {
        std::ifstream f("/proc/asound/cards");
        std::string line;
        while (std::getline(f, line)) {
            auto lb = line.find('[');
            auto rb = line.find(']', lb == std::string::npos ? 0 : lb + 1);
            if (lb == std::string::npos || rb == std::string::npos || rb <= lb + 1) continue;
            char *endp = nullptr;
            long idx = std::strtol(line.c_str(), &endp, 10);
            if (endp == line.c_str()) continue;
            std::string cid = trim_copy(line.substr(lb + 1, rb - lb - 1));
            if (!cid.empty()) card_ids[static_cast<int>(idx)] = cid;
        }
    }

    // Parse /proc/asound/pcm -> find lines with ": capture"
    // Format: "01-00: ... : playback 1 : capture 1"
    std::string preferred;
    std::string fallback;
    {
        std::ifstream f("/proc/asound/pcm");
        std::string line;
        while (std::getline(f, line)) {
            if (line.find("capture") == std::string::npos) continue;
            int card = -1, dev = -1;
            if (std::sscanf(line.c_str(), "%d-%d:", &card, &dev) != 2 || card < 0 || dev < 0) continue;
            auto it = card_ids.find(card);
            std::string spec = (it != card_ids.end())
                                   ? ("plughw:CARD=" + it->second + ",DEV=" + std::to_string(dev))
                                   : ("plughw:" + std::to_string(card) + "," + std::to_string(dev));
            if (it != card_ids.end() && it->second.find("ES8389") != std::string::npos) {
                preferred = spec;
                break;
            }
            if (fallback.empty()) fallback = spec;
        }
    }
    return !preferred.empty() ? preferred : fallback;
}

fs::path reserve_video_path(const fs::path &media_root, bool is_timelapse) {
    fs::path dir = media_root / "Videos";
    std::error_code ec;
    fs::create_directories(dir, ec);

    const auto now = system_clock::now();
    const auto ms = duration_cast<milliseconds>(now.time_since_epoch()).count() % 1000;
    const std::time_t tt = system_clock::to_time_t(now);
    std::tm tm_local{};
    ::localtime_r(&tt, &tm_local);

    char base[64];
    std::snprintf(base, sizeof(base), "cyber_%04d%02d%02d_%02d%02d%02d_%03d_%s",
                  tm_local.tm_year + 1900, tm_local.tm_mon + 1, tm_local.tm_mday,
                  tm_local.tm_hour, tm_local.tm_min, tm_local.tm_sec,
                  static_cast<int>(ms), is_timelapse ? "lapse" : "video");

    fs::path cand = dir / (std::string(base) + ".mp4");
    for (int suffix = 1; fs::exists(cand, ec) && suffix < 100; ++suffix) {
        cand = dir / (std::string(base) + "_" + std::to_string(suffix) + ".mp4");
    }
    return cand;
}

void yuv420_to_preview_rgb(const uint8_t *yuv,
                           uint32_t src_w,
                           uint32_t src_h,
                           uint32_t dst_w,
                           uint32_t dst_h,
                           std::vector<uint8_t> &out_rgb) {
    if (!yuv || src_w < 2 || src_h < 2 || dst_w == 0 || dst_h == 0) return;
    out_rgb.resize(static_cast<size_t>(dst_w) * dst_h * 3u);

    const uint32_t cw = src_w / 2u;
    const uint8_t *y_plane = yuv;
    const uint8_t *u_plane = yuv + static_cast<size_t>(src_w) * src_h;
    const uint8_t *v_plane = u_plane + static_cast<size_t>(cw) * (src_h / 2u);

    // Center-crop source to match dst aspect ratio (same look as viewfinder, no stretch)
    double src_ar = static_cast<double>(src_w) / static_cast<double>(src_h);
    double dst_ar = static_cast<double>(dst_w) / static_cast<double>(dst_h);
    uint32_t crop_x = 0, crop_y = 0, crop_w = src_w, crop_h = src_h;
    if (src_ar > dst_ar) {
        crop_w = std::max<uint32_t>(2u, static_cast<uint32_t>(src_h * dst_ar));
        crop_x = (src_w - crop_w) / 2u;
    } else if (src_ar < dst_ar) {
        crop_h = std::max<uint32_t>(2u, static_cast<uint32_t>(src_w / dst_ar));
        crop_y = (src_h - crop_h) / 2u;
    }

    auto clamp_u8 = [](int v) noexcept -> uint8_t {
        return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
    };

    for (uint32_t dy = 0; dy < dst_h; ++dy) {
        const uint32_t sy = crop_y + static_cast<uint32_t>((static_cast<uint64_t>(dy) * crop_h) / dst_h);
        const uint8_t *y_row = y_plane + static_cast<size_t>(sy) * src_w;
        const uint8_t *u_row = u_plane + static_cast<size_t>(sy >> 1) * cw;
        const uint8_t *v_row = v_plane + static_cast<size_t>(sy >> 1) * cw;
        uint8_t *drow = out_rgb.data() + static_cast<size_t>(dy) * dst_w * 3u;

        for (uint32_t dx = 0; dx < dst_w; ++dx) {
            const uint32_t sx = crop_x + static_cast<uint32_t>((static_cast<uint64_t>(dx) * crop_w) / dst_w);
            const int y = static_cast<int>(y_row[sx]);
            const int u = static_cast<int>(u_row[sx >> 1]) - 128;
            const int v = static_cast<int>(v_row[sx >> 1]) - 128;

            // Integer BT.601 full/limited approximation (fast for 320x170 live preview)
            const int r = y + ((359 * v) >> 8);
            const int g = y - ((88 * u + 183 * v) >> 8);
            const int b = y + ((454 * u) >> 8);
            drow[dx * 3 + 0] = clamp_u8(r);
            drow[dx * 3 + 1] = clamp_u8(g);
            drow[dx * 3 + 2] = clamp_u8(b);
        }
    }
}

// ---------- VideoRecorder ----------

VideoRecorder::~VideoRecorder() {
    if (active_.load() || pid_ > 0 || writer_.joinable()) {
        (void)stop();
    }
}

bool VideoRecorder::spawn_video_ffmpeg(std::string *err_out) {
    int pfd[2]{-1, -1};
    if (::pipe(pfd) != 0) {
        if (err_out) *err_out = std::string("pipe failed: ") + std::strerror(errno);
        return false;
    }
#ifdef F_SETPIPE_SZ
    (void)::fcntl(pfd[1], F_SETPIPE_SZ, 1024 * 1024);
#endif
    ::fcntl(pfd[1], F_SETFD, FD_CLOEXEC);

    // Single-input video-only ffmpeg: stays flat ~40-51 MB RSS forever on 512 MB CPZ
    // (avoids ffmpeg's multi-input -shortest FIFO buffering 100-350 MB of raw YUV frames).
    std::vector<std::string> args{
        "ffmpeg", "-nostdin", "-hide_banner", "-loglevel", "error", "-y",
        "-threads", "1", "-thread_queue_size", "4",
        "-f", "rawvideo", "-pix_fmt", "yuv420p",
        "-s", std::to_string(cfg_.w) + "x" + std::to_string(cfg_.h),
        "-r", std::to_string(cfg_.fps),
        "-i", "pipe:0",
        "-c:v", "h264_v4l2m2m",
        "-b:v", std::to_string(cfg_.bitrate),
        "-pix_fmt", "yuv420p",
        "-movflags", "+faststart",
        video_tmp_path_.string(),
    };

    std::vector<char *> argv;
    argv.reserve(args.size() + 1);
    for (const auto &a : args) argv.push_back(const_cast<char *>(a.c_str()));
    argv.push_back(nullptr);

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, pfd[0], STDIN_FILENO);
    posix_spawn_file_actions_addclose(&fa, pfd[0]);
    posix_spawn_file_actions_addclose(&fa, pfd[1]);
    posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    pid_t pid = -1;
    int rc = ::posix_spawnp(&pid, "ffmpeg", &fa, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    ::close(pfd[0]);

    if (rc != 0 || pid <= 0) {
        ::close(pfd[1]);
        if (err_out) *err_out = std::string("posix_spawnp(ffmpeg) failed: ") + std::strerror(rc);
        return false;
    }

    pipe_fd_ = pfd[1];
    pid_ = pid;
    return true;
}

void VideoRecorder::start_arecord_locked() noexcept {
    if (!want_audio_ || audio_dev_.empty() || audio_pid_ > 0) return;

    std::vector<std::string> args{
        "arecord", "-q",
        "-D", audio_dev_,
        "-f", "S16_LE",
        "-r", "48000",
        "-c", "1",
        audio_tmp_path_.string(),
    };
    std::vector<char *> argv;
    argv.reserve(args.size() + 1);
    for (const auto &a : args) argv.push_back(const_cast<char *>(a.c_str()));
    argv.push_back(nullptr);

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    pid_t apid = -1;
    int rc = ::posix_spawnp(&apid, "arecord", &fa, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    if (rc == 0 && apid > 0) {
        audio_pid_ = apid;
        has_audio_.store(true);
    } else {
        log_event("VIDEO", "arecord spawn failed on " + audio_dev_ + ", continuing video-only");
        has_audio_.store(false);
    }
}

void VideoRecorder::stop_arecord() noexcept {
    pid_t apid = -1;
    {
        std::lock_guard<std::mutex> lock(mu_);
        apid = audio_pid_;
        audio_pid_ = -1;
    }
    if (apid <= 0) return;
    // SIGINT lets arecord finalize the WAV RIFF header cleanly in ~15 ms.
    ::kill(apid, SIGINT);
    (void)wait_child_and_reap(apid, 1500, 3000);
}

bool VideoRecorder::start(const fs::path &media_root,
                          const VideoRecordConfig &cfg,
                          std::string *err_out) {
    if (active_.load()) return false;
    std::signal(SIGPIPE, SIG_IGN);

    cfg_ = cfg;
    if (cfg_.fps < 5 || cfg_.fps > 30) cfg_.fps = 20;
    if (cfg_.bitrate < 500000) cfg_.bitrate = 4000000;

    final_path_ = reserve_video_path(media_root, false);
    const std::string tag = std::to_string(::getpid()) + "_" + final_path_.filename().string();
    video_tmp_path_ = final_path_.parent_path() / (".tmp_v_" + tag);
    audio_tmp_path_ = final_path_.parent_path() / (".tmp_a_" + tag + ".wav");
    mux_tmp_path_ = final_path_.parent_path() / (".tmp_m_" + tag);

    audio_dev_ = cfg_.enable_audio
                     ? (cfg_.audio_device.empty() ? detect_alsa_capture_device() : cfg_.audio_device)
                     : std::string();
    want_audio_ = cfg_.enable_audio && !audio_dev_.empty();
    has_audio_.store(want_audio_);
    audio_pid_ = -1;

    if (!spawn_video_ffmpeg(err_out)) {
        return false;
    }

    stop_req_.store(false);
    failed_.store(false);
    frames_written_.store(0);
    frames_pushed_.store(0);
    {
        std::lock_guard<std::mutex> lock(mu_);
        latest_frame_.clear();
        has_frame_ = false;
        writer_err_.clear();
    }
    t_start_ = steady_clock::now();
    active_.store(true);
    writer_ = std::thread(&VideoRecorder::writer_loop, this);

    log_event("VIDEO", "start " + std::to_string(cfg_.w) + "x" + std::to_string(cfg_.h) +
                           "@" + std::to_string(cfg_.fps) + "fps br=" + std::to_string(cfg_.bitrate) +
                           " audio=" + (want_audio_ ? audio_dev_ : "off") +
                           " out=" + final_path_.string());
    return true;
}

void VideoRecorder::push_frame(const std::vector<uint8_t> &yuv420) {
    if (!active_.load() || failed_.load()) return;
    const size_t expected = static_cast<size_t>(cfg_.w) * cfg_.h * 3u / 2u;
    if (yuv420.size() != expected) return;

    {
        std::lock_guard<std::mutex> lock(mu_);
        latest_frame_ = yuv420;
        has_frame_ = true;
    }
    frames_pushed_.fetch_add(1, std::memory_order_relaxed);
    cv_.notify_one();
}

void VideoRecorder::writer_loop() {
    std::vector<uint8_t> local;
    {
        std::unique_lock<std::mutex> lock(mu_);
        cv_.wait(lock, [&]() { return stop_req_.load() || has_frame_; });
        if (stop_req_.load() || !has_frame_) {
            if (pipe_fd_ >= 0) { ::close(pipe_fd_); pipe_fd_ = -1; }
            return;
        }
        local = latest_frame_;
    }

    // Pace writes to exact 1/fps intervals so CFR H.264 matches arecord wall-clock 1:1.
    // Start arecord right when Frame 1 is accepted by h264_v4l2m2m so t=0 aligns within ~30 ms!
    const auto interval = microseconds(1000000 / cfg_.fps);
    auto next_tick = steady_clock::now();
    bool started_clock = false;

    while (true) {
        if (!write_all_fd(pipe_fd_, local.data(), local.size())) {
            {
                std::lock_guard<std::mutex> lock(mu_);
                writer_err_ = std::string("ffmpeg pipe write failed: ") + std::strerror(errno);
            }
            failed_.store(true);
            break;
        }
        frames_written_.fetch_add(1, std::memory_order_relaxed);
        const auto after_write = steady_clock::now();
        if (!started_clock) {
            started_clock = true;
            {
                std::lock_guard<std::mutex> lock(mu_);
                start_arecord_locked();
            }
            t_start_ = after_write;
            next_tick = after_write + interval;
        } else {
            next_tick += interval;
            if (next_tick + interval * 3 < after_write) {
                next_tick = after_write + interval;
            }
        }

        std::unique_lock<std::mutex> lock(mu_);
        cv_.wait_until(lock, next_tick, [&]() { return stop_req_.load(); });
        if (stop_req_.load()) break;
        if (has_frame_) local = latest_frame_;
    }

    if (pipe_fd_ >= 0) {
        ::close(pipe_fd_);
        pipe_fd_ = -1;
    }
}

int VideoRecorder::wait_child_and_reap(pid_t &pid, int soft_timeout_ms, int hard_timeout_ms) noexcept {
    if (pid <= 0) return -1;
    const auto t0 = steady_clock::now();
    bool sent_int = false;
    int status = 0;

    while (true) {
        pid_t w = ::waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            pid = -1;
            if (WIFEXITED(status)) return WEXITSTATUS(status);
            return -1;
        }
        if (w < 0 && errno != EINTR) {
            pid = -1;
            return -1;
        }
        const auto elapsed = duration_cast<milliseconds>(steady_clock::now() - t0).count();
        if (!sent_int && elapsed >= soft_timeout_ms) {
            ::kill(pid, SIGINT);
            sent_int = true;
        }
        if (elapsed >= hard_timeout_ms) {
            ::kill(pid, SIGKILL);
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            pid = -1;
            return -1;
        }
        std::this_thread::sleep_for(milliseconds(20));
    }
}

double VideoRecorder::elapsed_sec() const noexcept {
    if (!active_.load()) return 0.0;
    const uint64_t fw = frames_written_.load(std::memory_order_relaxed);
    if (fw == 0 || cfg_.fps == 0) return 0.0;
    return static_cast<double>(fw) / static_cast<double>(cfg_.fps);
}

VideoStopResult VideoRecorder::stop() {
    VideoStopResult res;
    res.audio_device = audio_dev_;
    res.path = final_path_;

    const auto t_flush = steady_clock::now();

    // Stop audio & video together so both end at the same wall-clock instant.
    stop_arecord();
    stop_req_.store(true);
    cv_.notify_all();
    if (writer_.joinable()) {
        writer_.join();
    }
    if (pipe_fd_ >= 0) {
        ::close(pipe_fd_);
        pipe_fd_ = -1;
    }
    // Reap arecord again in case writer_loop spawned it just before stop_req_.
    stop_arecord();

    int rc = wait_child_and_reap(pid_, 5000, 8000);
    active_.store(false);

    res.frames_written = frames_written_.load();
    res.frames_pushed = frames_pushed_.load();
    res.duration_s = (cfg_.fps > 0) ? (static_cast<double>(res.frames_written) / static_cast<double>(cfg_.fps)) : 0.0;

    std::error_code ec;
    const bool video_ok = (rc == 0 && !failed_.load() &&
                           fs::is_regular_file(video_tmp_path_, ec) &&
                           fs::file_size(video_tmp_path_, ec) > 1024);
    const bool audio_ok = (want_audio_ &&
                           fs::is_regular_file(audio_tmp_path_, ec) &&
                           fs::file_size(audio_tmp_path_, ec) > 1024);

    if (video_ok) {
        fs::path ready_file = video_tmp_path_;
        bool muxed_audio = false;

        if (audio_ok) {
            std::vector<std::string> mux_cmd{
                "ffmpeg", "-nostdin", "-hide_banner", "-loglevel", "error", "-y",
                "-threads", "1",
                "-i", video_tmp_path_.string(),
                "-i", audio_tmp_path_.string(),
                "-c:v", "copy",
                "-c:a", "aac", "-b:a", "96k",
                "-shortest", "-movflags", "+faststart",
                mux_tmp_path_.string(),
            };
            int mrc = run_subprocess_sync(mux_cmd);
            if (mrc == 0 && fs::is_regular_file(mux_tmp_path_, ec) && fs::file_size(mux_tmp_path_, ec) > 1024) {
                ready_file = mux_tmp_path_;
                muxed_audio = true;
            } else {
                log_event("VIDEO", "audio mux failed rc=" + std::to_string(mrc) + ", keeping video-only MP4");
                fs::remove(mux_tmp_path_, ec);
            }
        }

        ::chmod(ready_file.c_str(), 0644);
        fs::rename(ready_file, final_path_, ec);
        if (!ec) {
            res.ok = true;
            res.has_audio = muxed_audio;
            res.bytes = fs::file_size(final_path_, ec);
        } else {
            res.error = "rename mp4 failed: " + ec.message();
        }
    } else {
        {
            std::lock_guard<std::mutex> lock(mu_);
            res.error = writer_err_.empty()
                            ? ("ffmpeg exit rc=" + std::to_string(rc))
                            : writer_err_;
        }
    }

    fs::remove(video_tmp_path_, ec);
    fs::remove(audio_tmp_path_, ec);
    fs::remove(mux_tmp_path_, ec);
    res.flush_ms = duration<double, std::milli>(steady_clock::now() - t_flush).count();

    std::ostringstream ls;
    ls << (res.ok ? "saved " : "failed ")
       << "path=" << final_path_.string()
       << " bytes=" << res.bytes
       << " frames_w=" << res.frames_written
       << " frames_p=" << res.frames_pushed
       << " dur_s=" << std::fixed << std::setprecision(2) << res.duration_s
       << " flush_ms=" << std::setprecision(1) << res.flush_ms
       << " audio=" << (res.has_audio ? res.audio_device : "off");
    if (!res.error.empty()) ls << " err=" << res.error;
    ls << " " << proc_mem_str() << " | " << mem_snapshot();
    log_event(res.ok ? "VIDEO" : "ERR", ls.str());
    return res;
}

// ---------- TimelapseSession ----------

TimelapseSession::~TimelapseSession() {
    abort();
}

bool TimelapseSession::start(const fs::path &media_root, int interval_ms, std::string *err_out) {
    abort();
    media_root_ = media_root;
    interval_ms_ = std::max(200, interval_ms);
    frames_ = 0;

    fs::path videos_dir = media_root_ / "Videos";
    std::error_code ec;
    fs::create_directories(videos_dir, ec);
    if (ec) {
        if (err_out) *err_out = "create Videos dir failed: " + ec.message();
        return false;
    }

    const auto ts = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    spool_dir_ = videos_dir / (".lapse_" + std::to_string(::getpid()) + "_" + std::to_string(ts));
    fs::create_directories(spool_dir_, ec);
    if (ec) {
        if (err_out) *err_out = "create spool dir failed: " + ec.message();
        return false;
    }

    active_ = true;
    t_next_ = steady_clock::now();  // first frame due immediately
    log_event("LAPSE", "start interval_ms=" + std::to_string(interval_ms_) +
                           " spool=" + spool_dir_.string());
    return true;
}

bool TimelapseSession::add_frame(const RgbImage &img, std::string *err_out) {
    if (!active_) return false;
    char fname[32];
    std::snprintf(fname, sizeof(fname), "frame_%05u.jpg", frames_ + 1u);
    fs::path dst = spool_dir_ / fname;
    try {
        (void)save_jpeg_atomic(img, dst, 90);
        ++frames_;
        mark_captured_now();
        return true;
    } catch (const std::exception &e) {
        if (err_out) *err_out = e.what();
        log_event("ERR", std::string("lapse frame save failed: ") + e.what());
        return false;
    }
}

bool TimelapseSession::due_now() const noexcept {
    return active_ && steady_clock::now() >= t_next_;
}

int TimelapseSession::next_due_ms() const noexcept {
    if (!active_) return 0;
    auto rem = duration_cast<milliseconds>(t_next_ - steady_clock::now()).count();
    return rem > 0 ? static_cast<int>(rem) : 0;
}

void TimelapseSession::mark_captured_now() noexcept {
    t_next_ = steady_clock::now() + milliseconds(interval_ms_);
}

TimelapseResult TimelapseSession::finish(int playback_fps) {
    TimelapseResult res;
    if (!active_) return res;
    active_ = false;
    res.frames = frames_;

    std::error_code ec;
    if (frames_ == 0) {
        fs::remove_all(spool_dir_, ec);
        spool_dir_.clear();
        res.error = "NO FRAMES CAPTURED";
        return res;
    }

    const int fps = std::clamp(playback_fps, 5, 30);
    const fs::path final_path = reserve_video_path(media_root_, true);
    const fs::path tmp_path = final_path.parent_path() /
                              (".tmp_" + std::to_string(::getpid()) + "_" + final_path.filename().string());
    const std::string pattern = (spool_dir_ / "frame_%05d.jpg").string();

    const auto t0 = steady_clock::now();
    // Try hardware H.264 first, then fall back to libx264 ultrafast if needed (e.g. single frame).
    std::vector<std::string> hw_cmd{
        "ffmpeg", "-nostdin", "-hide_banner", "-loglevel", "error", "-y",
        "-framerate", std::to_string(fps), "-i", pattern,
        "-c:v", "h264_v4l2m2m", "-b:v", "6000000", "-pix_fmt", "yuv420p",
        "-movflags", "+faststart", tmp_path.string()
    };
    int rc = run_subprocess_sync(hw_cmd);
    if (rc != 0 || !fs::is_regular_file(tmp_path, ec) || fs::file_size(tmp_path, ec) <= 1024) {
        fs::remove(tmp_path, ec);
        std::vector<std::string> sw_cmd{
            "ffmpeg", "-nostdin", "-hide_banner", "-loglevel", "error", "-y",
            "-framerate", std::to_string(fps), "-i", pattern,
            "-c:v", "libx264", "-preset", "ultrafast", "-crf", "23", "-pix_fmt", "yuv420p",
            "-movflags", "+faststart", tmp_path.string()
        };
        rc = run_subprocess_sync(sw_cmd);
    }
    res.encode_ms = duration<double, std::milli>(steady_clock::now() - t0).count();

    if (rc == 0 && fs::is_regular_file(tmp_path, ec) && fs::file_size(tmp_path, ec) > 1024) {
        ::chmod(tmp_path.c_str(), 0644);
        fs::rename(tmp_path, final_path, ec);
        if (!ec) {
            res.ok = true;
            res.path = final_path;
            res.bytes = fs::file_size(final_path, ec);
            fs::remove_all(spool_dir_, ec);
            spool_dir_.clear();
        } else {
            res.error = "rename lapse mp4 failed: " + ec.message();
            fs::remove(tmp_path, ec);
        }
    } else {
        res.error = "ffmpeg lapse export failed rc=" + std::to_string(rc);
        fs::remove(tmp_path, ec);
    }

    std::ostringstream ls;
    ls << (res.ok ? "saved " : "failed ")
       << "path=" << final_path.string()
       << " frames=" << res.frames
       << " bytes=" << res.bytes
       << " enc_ms=" << std::fixed << std::setprecision(1) << res.encode_ms;
    if (!res.error.empty()) ls << " err=" << res.error;
    ls << " " << proc_mem_str() << " | " << mem_snapshot();
    log_event(res.ok ? "LAPSE" : "ERR", ls.str());
    return res;
}

void TimelapseSession::abort() noexcept {
    if (!spool_dir_.empty()) {
        std::error_code ec;
        fs::remove_all(spool_dir_, ec);
        spool_dir_.clear();
    }
    active_ = false;
    frames_ = 0;
}

}  // namespace fb
