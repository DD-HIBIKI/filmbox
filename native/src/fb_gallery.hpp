#pragma once
// FilmBox Native — fast low-RAM native RGB565 Gallery.
// Uses libturbojpeg scaled DCT decode (1/8 scale for 8MP -> ~15 ms, <1 MB RAM) for JPEGs,
// and lightweight ffmpeg pipe for MP4/GIF thumbnails & video playback.

#include "fb_canvas.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace fb {

enum class MediaKind {
    Photo,
    Video,
    Timelapse,
    Gif,
};

struct MediaEntry {
    std::filesystem::path path;
    std::string rel_path;  // e.g. "Photos/cyber_..._8mp.jpg"
    MediaKind kind = MediaKind::Photo;
    uint64_t size_bytes = 0;
    int64_t mtime_sec = 0;
};

// Scan <media_root>/{Photos,Videos,GIFs} for valid media files (skips hidden/.tmp/.partial),
// sorted newest-first.
std::vector<MediaEntry> scan_media_library(const std::filesystem::path &media_root);

// Decode a JPEG scaled to fit within (max_w, max_h) via libturbojpeg DCT scaling (fast, <1 MB).
// Also returns original image dimensions (orig_w, orig_h).
bool decode_jpeg_scaled_rgb(const std::filesystem::path &path,
                            uint32_t max_w,
                            uint32_t max_h,
                            std::vector<uint8_t> &out_rgb,
                            uint32_t &out_w,
                            uint32_t &out_h,
                            uint32_t *orig_w = nullptr,
                            uint32_t *orig_h = nullptr);

// Compress a small JPEG thumbnail in memory (used by Wi-Fi HTTP gallery /thumb/ endpoint).
bool make_jpeg_thumbnail_bytes(const std::filesystem::path &path,
                               uint32_t max_w,
                               uint32_t max_h,
                               std::vector<uint8_t> &out_jpeg,
                               int quality = 80);

enum class GalleryAction {
    None,
    Back,
    OpenShare,
};

class NativeGallery {
public:
    NativeGallery(const std::filesystem::path &media_root, uint32_t canvas_w, uint32_t canvas_h);
    ~NativeGallery();

    NativeGallery(const NativeGallery &) = delete;
    NativeGallery &operator=(const NativeGallery &) = delete;

    void refresh();
    GalleryAction handle_key(uint16_t code, int32_t value);
    void tick();
    void draw(Canvas &c) const;

    size_t count() const noexcept { return visible_.size(); }
    size_t index() const noexcept { return index_; }
    const MediaEntry *current() const noexcept {
        return visible_.empty() ? nullptr : &visible_[index_];
    }

private:
    void apply_filter();
    void load_current(bool play_video = false);
    void stop_video_pipe() noexcept;
    void confirm_or_delete();

    std::filesystem::path root_;
    uint32_t cw_ = 320;
    uint32_t ch_ = 170;
    uint32_t view_y_ = 14;
    uint32_t view_h_ = 122;

    std::vector<MediaEntry> all_;
    std::vector<MediaEntry> visible_;
    int category_ = 0;  // 0=ALL, 1=PHOTO, 2=VIDEO, 3=LAPSE, 4=GIF
    size_t index_ = 0;

    bool show_info_ = false;
    bool confirm_delete_ = false;
    std::string status_;
    uint32_t cur_orig_w_ = 0;
    uint32_t cur_orig_h_ = 0;

    // Decoded display frame (RGB565 letterboxed into cw_ x view_h_)
    std::vector<uint16_t> view_rgb565_;
    bool view_valid_ = false;

    // Video/non-JPEG ffmpeg reader pipe
    int pipe_fd_ = -1;
    pid_t pipe_pid_ = -1;
    std::vector<uint8_t> pipe_buf_;
    size_t pipe_used_ = 0;
    bool video_playing_ = false;
    bool video_single_frame_ = true;
};

}  // namespace fb
