#pragma once
// FilmBox Native — hardware H.264 (h264_v4l2m2m) + ALSA AAC video recorder & timelapse MP4 exporter.
// Designed for 512 MB Raspberry Pi / Cardputer Zero:
//   - Bounded 2-slot double-buffer (never OOMs even on multi-minute recordings)
//   - Wall-clock CFR pacing keeps A/V sync tight even in low-light AE
//   - Auto-detects onboard ES8389Audio ALSA mic (with FILMBOX_AUDIO_DEVICE override & silent fallback)
//   - Atomic temp-file + chmod 0644 + rename on finalization

#include "fb_geometry.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fb {

// Detect capture ALSA device (honors FILMBOX_AUDIO_DEVICE; prefers ES8389Audio).
// Returns "" if no capture device is found or audio is disabled via env ("none"/"off").
std::string detect_alsa_capture_device();

// Reserve <media_root>/Videos/cyber_YYYYMMDD_HHMMSS_mmm_{video|lapse}.mp4.
std::filesystem::path reserve_video_path(const std::filesystem::path &media_root, bool is_timelapse);

// Fast BT.601 YUV420p -> RGB888 downscale for live 320x170 viewfinder during video recording.
void yuv420_to_preview_rgb(const uint8_t *yuv,
                           uint32_t src_w,
                           uint32_t src_h,
                           uint32_t dst_w,
                           uint32_t dst_h,
                           std::vector<uint8_t> &out_rgb);

struct VideoRecordConfig {
    uint32_t w = 1280;
    uint32_t h = 720;
    uint32_t fps = 20;
    uint32_t bitrate = 4000000;
    bool enable_audio = true;
    std::string audio_device;  // empty = auto-detect
};

struct VideoStopResult {
    bool ok = false;
    std::filesystem::path path;
    uint64_t bytes = 0;
    uint64_t frames_written = 0;
    uint64_t frames_pushed = 0;
    double duration_s = 0.0;
    double flush_ms = 0.0;
    bool has_audio = false;
    std::string audio_device;
    std::string error;
};

class VideoRecorder {
public:
    VideoRecorder() = default;
    ~VideoRecorder();

    VideoRecorder(const VideoRecorder &) = delete;
    VideoRecorder &operator=(const VideoRecorder &) = delete;

    bool start(const std::filesystem::path &media_root,
               const VideoRecordConfig &cfg,
               std::string *err_out = nullptr);

    // Non-blocking: stores latest YUV420p frame for the wall-clock CFR writer thread.
    void push_frame(const std::vector<uint8_t> &yuv420);

    // Stop writer, flush MP4 trailer, chmod 0644, atomic rename to final path.
    VideoStopResult stop();

    bool active() const noexcept { return active_.load(); }
    bool failed() const noexcept { return failed_.load(); }
    bool has_audio() const noexcept { return has_audio_.load(); }
    const std::string &audio_device() const noexcept { return audio_dev_; }
    double elapsed_sec() const noexcept;
    uint64_t frames_written() const noexcept { return frames_written_.load(); }

private:
    bool spawn_video_ffmpeg(std::string *err_out);
    void start_arecord_locked() noexcept;
    void stop_arecord() noexcept;
    void writer_loop();
    int wait_child_and_reap(pid_t &pid, int soft_timeout_ms, int hard_timeout_ms) noexcept;

    VideoRecordConfig cfg_{};
    std::filesystem::path final_path_;
    std::filesystem::path video_tmp_path_;
    std::filesystem::path audio_tmp_path_;
    std::filesystem::path mux_tmp_path_;
    std::string audio_dev_;
    bool want_audio_ = false;
    std::atomic<bool> has_audio_{false};

    int pipe_fd_ = -1;
    pid_t pid_ = -1;
    pid_t audio_pid_ = -1;
    std::atomic<bool> active_{false};
    std::atomic<bool> stop_req_{false};
    std::atomic<bool> failed_{false};
    std::atomic<uint64_t> frames_written_{0};
    std::atomic<uint64_t> frames_pushed_{0};

    std::chrono::steady_clock::time_point t_start_{};
    std::mutex mu_;
    std::condition_variable cv_;
    std::vector<uint8_t> latest_frame_;
    bool has_frame_ = false;
    std::string writer_err_;
    std::thread writer_;
};

struct TimelapseResult {
    bool ok = false;
    std::filesystem::path path;
    uint64_t bytes = 0;
    uint32_t frames = 0;
    double encode_ms = 0.0;
    std::string error;
};

class TimelapseSession {
public:
    TimelapseSession() = default;
    ~TimelapseSession();

    TimelapseSession(const TimelapseSession &) = delete;
    TimelapseSession &operator=(const TimelapseSession &) = delete;

    bool start(const std::filesystem::path &media_root, int interval_ms, std::string *err_out = nullptr);
    bool add_frame(const RgbImage &img, std::string *err_out = nullptr);
    TimelapseResult finish(int playback_fps = 15);
    void abort() noexcept;

    bool active() const noexcept { return active_; }
    uint32_t frames() const noexcept { return frames_; }
    int interval_ms() const noexcept { return interval_ms_; }
    bool due_now() const noexcept;
    int next_due_ms() const noexcept;
    void mark_captured_now() noexcept;

private:
    bool active_ = false;
    std::filesystem::path media_root_;
    std::filesystem::path spool_dir_;
    int interval_ms_ = 5000;
    uint32_t frames_ = 0;
    std::chrono::steady_clock::time_point t_next_{};
};

}  // namespace fb
