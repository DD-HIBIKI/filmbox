#include "fb_gallery.hpp"
#include "fb_ui.hpp"

#include <fcntl.h>
#include <linux/input.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <turbojpeg.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <stdexcept>

extern char **environ;

namespace fb {

namespace {

std::string lower_str(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string upper_str(std::string s) {
    for (char &c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

MediaKind classify_file(const std::filesystem::path &p) {
    std::string ext = lower_str(p.extension().string());
    std::string name = lower_str(p.filename().string());
    if (ext == ".mp4") {
        return (name.find("lapse") != std::string::npos) ? MediaKind::Timelapse : MediaKind::Video;
    }
    if (ext == ".gif") return MediaKind::Gif;
    return MediaKind::Photo;
}

bool is_supported_media(const std::filesystem::path &p) {
    std::string name = p.filename().string();
    if (name.empty() || name[0] == '.') return false;
    std::string low = lower_str(name);
    if (low.find(".tmp") != std::string::npos || low.find(".partial") != std::string::npos) return false;
    std::string ext = lower_str(p.extension().string());
    return ext == ".jpg" || ext == ".jpeg" || ext == ".png" || ext == ".mp4" || ext == ".gif";
}

bool is_jpeg_file(const std::filesystem::path &p) {
    std::string ext = lower_str(p.extension().string());
    return ext == ".jpg" || ext == ".jpeg";
}

void letterbox_rgb_to_565(const uint8_t *rgb,
                          uint32_t sw,
                          uint32_t sh,
                          uint32_t dw,
                          uint32_t dh,
                          std::vector<uint16_t> &dst) {
    dst.assign(static_cast<size_t>(dw) * dh, palette::kBg);
    if (!rgb || sw == 0 || sh == 0 || dw == 0 || dh == 0) return;

    uint32_t fw = dw;
    uint32_t fh = std::max<uint32_t>(1, static_cast<uint32_t>(static_cast<uint64_t>(dw) * sh / sw));
    if (fh > dh) {
        fh = dh;
        fw = std::max<uint32_t>(1, static_cast<uint32_t>(static_cast<uint64_t>(dh) * sw / sh));
    }
    const uint32_t ox = (dw - fw) / 2u;
    const uint32_t oy = (dh - fh) / 2u;

    for (uint32_t y = 0; y < fh; ++y) {
        const uint32_t sy = static_cast<uint32_t>(static_cast<uint64_t>(y) * sh / fh);
        const uint8_t *srow = rgb + static_cast<size_t>(sy) * sw * 3u;
        uint16_t *drow = dst.data() + static_cast<size_t>(oy + y) * dw + ox;
        for (uint32_t x = 0; x < fw; ++x) {
            const uint32_t sx = static_cast<uint32_t>(static_cast<uint64_t>(x) * sw / fw);
            const uint8_t *p = srow + sx * 3u;
            drow[x] = pack565(p[0], p[1], p[2]);
        }
    }
}

pid_t spawn_pipe_stdout(const std::vector<std::string> &args, int out_fd, int close_fd) {
    std::vector<char *> argv;
    argv.reserve(args.size() + 1);
    for (const auto &s : args) argv.push_back(const_cast<char *>(s.c_str()));
    argv.push_back(nullptr);

    posix_spawn_file_actions_t fa;
    if (posix_spawn_file_actions_init(&fa) != 0) return -1;
    posix_spawn_file_actions_adddup2(&fa, out_fd, STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&fa, out_fd);
    if (close_fd >= 0) posix_spawn_file_actions_addclose(&fa, close_fd);
    int devnull = ::open("/dev/null", O_RDWR | O_CLOEXEC);
    if (devnull >= 0) {
        posix_spawn_file_actions_adddup2(&fa, devnull, STDIN_FILENO);
        posix_spawn_file_actions_adddup2(&fa, devnull, STDERR_FILENO);
    }

    pid_t pid = -1;
    int rc = ::posix_spawnp(&pid, argv[0], &fa, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    if (devnull >= 0) ::close(devnull);
    return (rc == 0) ? pid : -1;
}

}  // namespace

std::vector<MediaEntry> scan_media_library(const std::filesystem::path &media_root) {
    namespace fs = std::filesystem;
    std::vector<MediaEntry> out;
    const std::array<const char *, 3> subdirs{"Photos", "Videos", "GIFs"};

    for (const char *sub : subdirs) {
        fs::path dir = media_root / sub;
        std::error_code ec;
        if (!fs::is_directory(dir, ec)) continue;
        for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
             it != end && !ec; it.increment(ec)) {
            std::error_code e2;
            if (!it->is_regular_file(e2)) continue;
            const fs::path p = it->path();
            if (!is_supported_media(p)) continue;

            MediaEntry m;
            m.path = p;
            m.rel_path = std::string(sub) + "/" + p.filename().string();
            m.kind = classify_file(p);
            m.size_bytes = fs::file_size(p, e2);
            auto ftime = fs::last_write_time(p, e2);
            if (!e2) {
                auto sctp = std::chrono::time_point_cast<std::chrono::seconds>(
                    ftime - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
                m.mtime_sec = sctp.time_since_epoch().count();
            }
            out.push_back(std::move(m));
        }
    }

    std::sort(out.begin(), out.end(), [](const MediaEntry &a, const MediaEntry &b) {
        if (a.mtime_sec != b.mtime_sec) return a.mtime_sec > b.mtime_sec;
        return a.rel_path > b.rel_path;
    });
    return out;
}

bool decode_jpeg_scaled_rgb(const std::filesystem::path &path,
                            uint32_t max_w,
                            uint32_t max_h,
                            std::vector<uint8_t> &out_rgb,
                            uint32_t &out_w,
                            uint32_t &out_h,
                            uint32_t *orig_w,
                            uint32_t *orig_h) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return false;
    std::streamsize sz = in.tellg();
    if (sz <= 0 || sz > 24 * 1024 * 1024) return false;
    in.seekg(0, std::ios::beg);
    std::vector<unsigned char> jbuf(static_cast<size_t>(sz));
    if (!in.read(reinterpret_cast<char *>(jbuf.data()), sz)) return false;

    tjhandle dec = tjInitDecompress();
    if (!dec) return false;

    int w = 0, h = 0, subsamp = 0, cspace = 0;
    if (tjDecompressHeader3(dec, jbuf.data(), static_cast<unsigned long>(jbuf.size()),
                            &w, &h, &subsamp, &cspace) != 0 || w <= 0 || h <= 0) {
        tjDestroy(dec);
        return false;
    }
    if (orig_w) *orig_w = static_cast<uint32_t>(w);
    if (orig_h) *orig_h = static_cast<uint32_t>(h);

    // Choose smallest DCT scaling factor whose result is still >= target display size.
    int nfactors = 0;
    tjscalingfactor *factors = tjGetScalingFactors(&nfactors);
    int dw = w, dh = h;
    if (factors && nfactors > 0) {
        for (int i = 0; i < nfactors; ++i) {
            int sw = TJSCALED(w, factors[i]);
            int sh = TJSCALED(h, factors[i]);
            if (sw >= static_cast<int>(max_w) && sh >= static_cast<int>(max_h)) {
                if (sw * sh < dw * dh) {
                    dw = sw;
                    dh = sh;
                }
            }
        }
        // If image is smaller than target, pick smallest factor >= min(w,max_w)
        if (dw > static_cast<int>(max_w) * 2 && dh > static_cast<int>(max_h) * 2) {
            for (int i = 0; i < nfactors; ++i) {
                int sw = TJSCALED(w, factors[i]);
                int sh = TJSCALED(h, factors[i]);
                if (sw * sh < dw * dh && sw >= 160 && sh >= 120) {
                    dw = sw;
                    dh = sh;
                }
            }
        }
    }

    out_w = static_cast<uint32_t>(dw);
    out_h = static_cast<uint32_t>(dh);
    out_rgb.resize(static_cast<size_t>(dw) * dh * 3u);
    int rc = tjDecompress2(dec, jbuf.data(), static_cast<unsigned long>(jbuf.size()),
                           out_rgb.data(), dw, dw * 3, dh, TJPF_RGB,
                           TJFLAG_FASTDCT | TJFLAG_FASTUPSAMPLE);
    tjDestroy(dec);
    return rc == 0;
}

bool make_jpeg_thumbnail_bytes(const std::filesystem::path &path,
                               uint32_t max_w,
                               uint32_t max_h,
                               std::vector<uint8_t> &out_jpeg,
                               int quality) {
    if (!is_jpeg_file(path)) return false;
    std::vector<uint8_t> rgb;
    uint32_t sw = 0, sh = 0;
    if (!decode_jpeg_scaled_rgb(path, max_w, max_h, rgb, sw, sh)) return false;

    tjhandle enc = tjInitCompress();
    if (!enc) return false;
    unsigned char *jptr = nullptr;
    unsigned long jsz = 0;
    int rc = tjCompress2(enc, rgb.data(), static_cast<int>(sw), static_cast<int>(sw * 3u),
                         static_cast<int>(sh), TJPF_RGB, &jptr, &jsz, TJSAMP_420,
                         std::clamp(quality, 40, 95), TJFLAG_FASTDCT);
    tjDestroy(enc);
    if (rc != 0 || !jptr || jsz == 0) {
        if (jptr) tjFree(jptr);
        return false;
    }
    out_jpeg.assign(jptr, jptr + jsz);
    tjFree(jptr);
    return true;
}

NativeGallery::NativeGallery(const std::filesystem::path &media_root, uint32_t canvas_w, uint32_t canvas_h)
    : root_(media_root), cw_(canvas_w), ch_(canvas_h) {
    view_y_ = 14;
    view_h_ = (ch_ > 48) ? (ch_ - 48) : ch_;
    view_rgb565_.assign(static_cast<size_t>(cw_) * view_h_, palette::kBg);
    pipe_buf_.resize(static_cast<size_t>(cw_) * view_h_ * 2u);
    refresh();
}

NativeGallery::~NativeGallery() {
    stop_video_pipe();
}

void NativeGallery::stop_video_pipe() noexcept {
    if (pipe_fd_ >= 0) {
        ::close(pipe_fd_);
        pipe_fd_ = -1;
    }
    if (pipe_pid_ > 0) {
        ::kill(pipe_pid_, SIGKILL);
        int st = 0;
        while (::waitpid(pipe_pid_, &st, 0) < 0 && errno == EINTR) {}
        pipe_pid_ = -1;
    }
    pipe_used_ = 0;
    video_playing_ = false;
}

void NativeGallery::refresh() {
    all_ = scan_media_library(root_);
    apply_filter();
}

void NativeGallery::apply_filter() {
    visible_.clear();
    for (const auto &e : all_) {
        bool ok = (category_ == 0) ||
                  (category_ == 1 && e.kind == MediaKind::Photo) ||
                  (category_ == 2 && e.kind == MediaKind::Video) ||
                  (category_ == 3 && e.kind == MediaKind::Timelapse) ||
                  (category_ == 4 && e.kind == MediaKind::Gif);
        if (ok) visible_.push_back(e);
    }
    if (index_ >= visible_.size()) index_ = 0;
    load_current(false);
}

void NativeGallery::load_current(bool play_video) {
    stop_video_pipe();
    confirm_delete_ = false;
    view_valid_ = false;
    cur_orig_w_ = cur_orig_h_ = 0;
    status_.clear();

    if (visible_.empty()) {
        view_rgb565_.assign(static_cast<size_t>(cw_) * view_h_, palette::kBg);
        status_ = "NO MEDIA YET";
        return;
    }

    const MediaEntry &cur = visible_[index_];
    if (is_jpeg_file(cur.path)) {
        std::vector<uint8_t> rgb;
        uint32_t sw = 0, sh = 0;
        if (decode_jpeg_scaled_rgb(cur.path, cw_, view_h_, rgb, sw, sh, &cur_orig_w_, &cur_orig_h_)) {
            letterbox_rgb_to_565(rgb.data(), sw, sh, cw_, view_h_, view_rgb565_);
            view_valid_ = true;
            status_ = "READY";
        } else {
            status_ = "JPEG DECODE ERR";
        }
        return;
    }

    // Video / GIF / PNG: decode via lightweight single-threaded ffmpeg pipe
    int pfd[2]{-1, -1};
    if (::pipe2(pfd, O_CLOEXEC) != 0) {
        status_ = "PIPE ERR";
        return;
    }
    std::string vf = std::string(play_video ? "fps=10," : "") +
                     "scale=" + std::to_string(cw_) + ":" + std::to_string(view_h_) +
                     ":force_original_aspect_ratio=decrease,pad=" +
                     std::to_string(cw_) + ":" + std::to_string(view_h_) +
                     ":(ow-iw)/2:(oh-ih)/2,setsar=1";
    std::vector<std::string> args = {
        "ffmpeg", "-nostdin", "-hide_banner", "-loglevel", "error",
        "-threads", "1", "-filter_threads", "1",
    };
    if (play_video) args.push_back("-re");
    args.insert(args.end(), {
        "-i", cur.path.string(), "-an", "-sn",
        "-vf", vf, "-pix_fmt", "rgb565le",
    });
    if (!play_video) {
        args.insert(args.end(), {"-frames:v", "1"});
    }
    args.insert(args.end(), {"-threads", "1", "-f", "rawvideo", "pipe:1"});

    pipe_pid_ = spawn_pipe_stdout(args, pfd[1], pfd[0]);
    ::close(pfd[1]);
    if (pipe_pid_ < 0) {
        ::close(pfd[0]);
        status_ = "FFMPEG ERR";
        return;
    }
    pipe_fd_ = pfd[0];
    ::fcntl(pipe_fd_, F_SETFL, ::fcntl(pipe_fd_, F_GETFL) | O_NONBLOCK);
    pipe_used_ = 0;
    video_single_frame_ = !play_video;
    video_playing_ = play_video;
    status_ = play_video ? "PLAYING (5 STOP)" : "LOADING...";
}

void NativeGallery::tick() {
    if (pipe_fd_ < 0) return;
    while (pipe_used_ < pipe_buf_.size()) {
        ssize_t n = ::read(pipe_fd_, pipe_buf_.data() + pipe_used_, pipe_buf_.size() - pipe_used_);
        if (n > 0) {
            pipe_used_ += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        // EOF or error
        stop_video_pipe();
        status_ = view_valid_ ? "5 PLAY" : "DECODE FAILED";
        return;
    }
    // Full RGB565 frame received
    std::memcpy(view_rgb565_.data(), pipe_buf_.data(), pipe_buf_.size());
    pipe_used_ = 0;
    view_valid_ = true;
    if (video_single_frame_) {
        stop_video_pipe();
        status_ = (current() && current()->kind != MediaKind::Photo) ? "5 PLAY" : "READY";
    }
}

void NativeGallery::confirm_or_delete() {
    if (visible_.empty()) return;
    if (!confirm_delete_) {
        confirm_delete_ = true;
        status_ = "PRESS X AGAIN TO DELETE";
        return;
    }
    stop_video_pipe();
    const auto target = visible_[index_].path;
    std::error_code ec;
    if (!std::filesystem::remove(target, ec)) {
        confirm_delete_ = false;
        status_ = "DELETE FAILED";
        return;
    }
    all_.erase(std::remove_if(all_.begin(), all_.end(),
                              [&](const MediaEntry &m) { return m.path == target; }),
               all_.end());
    visible_.erase(visible_.begin() + static_cast<std::ptrdiff_t>(index_));
    if (index_ >= visible_.size() && !visible_.empty()) index_ = visible_.size() - 1;
    confirm_delete_ = false;
    load_current(false);
    if (!visible_.empty()) status_ = "DELETED";
}

GalleryAction NativeGallery::handle_key(uint16_t code, int32_t value) {
    const bool is_nav = (code == KEY_LEFT || code == KEY_RIGHT || code == KEY_UP || code == KEY_DOWN ||
                         code == KEY_COMMA || code == KEY_SLASH || code == KEY_SEMICOLON || code == KEY_DOT ||
                         code == KEY_A || code == KEY_D || code == KEY_4 || code == KEY_6);
    if (value != 1 && !(value == 2 && is_nav)) {
        return GalleryAction::None;
    }
    if (code != KEY_X && confirm_delete_) {
        confirm_delete_ = false;
        status_ = "READY";
    }

    switch (code) {
        case KEY_ESC:
        case KEY_0:
        case KEY_9:
        case KEY_G:
        case KEY_Q:
            stop_video_pipe();
            return GalleryAction::Back;
        case KEY_W:
            stop_video_pipe();
            return GalleryAction::OpenShare;
        case KEY_LEFT:
        case KEY_UP:
        case KEY_COMMA:
        case KEY_SEMICOLON:
        case KEY_A:
        case KEY_4:
            if (!visible_.empty()) {
                index_ = (index_ + visible_.size() - 1) % visible_.size();
                load_current(false);
            }
            break;
        case KEY_RIGHT:
        case KEY_DOWN:
        case KEY_SLASH:
        case KEY_DOT:
        case KEY_D:
        case KEY_6:
            if (!visible_.empty()) {
                index_ = (index_ + 1) % visible_.size();
                load_current(false);
            }
            break;
        case KEY_5:
        case KEY_ENTER:
        case KEY_SPACE:
            if (current() && current()->kind != MediaKind::Photo) {
                if (video_playing_) {
                    stop_video_pipe();
                    status_ = "STOPPED (5 PLAY)";
                } else {
                    load_current(true);
                }
            }
            break;
        case KEY_F:
            category_ = (category_ + 1) % 5;
            index_ = 0;
            apply_filter();
            break;
        case KEY_I:
            show_info_ = !show_info_;
            break;
        case KEY_X:
            confirm_or_delete();
            break;
        default:
            break;
    }
    return GalleryAction::None;
}

void NativeGallery::draw(Canvas &c) const {
    static constexpr std::array<const char *, 5> kCatNames{"ALL", "PHOTO", "VIDEO", "LAPSE", "GIF"};
    c.leatherette(0, 0, c.w, c.h);

    // Fujifilm brushed-silver top plate (14 px)
    c.brushed_silver(0, 0, c.w, view_y_);
    c.rect(4, 4, 5, 5, palette::kFujiRed);
    std::string head = std::string(kCatNames[static_cast<size_t>(category_)]) + " ";
    if (visible_.empty()) {
        head += "0/0";
    } else {
        head += std::to_string(index_ + 1) + "/" + std::to_string(visible_.size());
    }
    c.text3(12, 4, head, palette::kDarkText);
    c.text3(c.w - 84u, 4, "W SHARE   0 BACK", palette::kSilverEdge);

    // Main thumbnail viewport
    if (view_valid_) {
        const uint32_t rows = std::min(view_h_, c.h - view_y_);
        const uint32_t cols = std::min(cw_, c.w);
        for (uint32_t y = 0; y < rows; ++y) {
            std::memcpy(c.pixels.data() + static_cast<size_t>(view_y_ + y) * c.w,
                        view_rgb565_.data() + static_cast<size_t>(y) * cw_,
                        static_cast<size_t>(cols) * sizeof(uint16_t));
        }
    } else {
        const std::string msg = visible_.empty() ? "NO PHOTOS OR VIDEOS" : status_;
        uint32_t tw = Canvas::text_width(msg);
        c.text((c.w > tw) ? (c.w - tw) / 2u : 8u, view_y_ + view_h_ / 2u - 4u, msg, palette::kMuted);
    }

    // Optional info overlay panel
    if (show_info_ && current()) {
        const MediaEntry &cur = *current();
        c.blend_rect(4, view_y_ + view_h_ - 34u, c.w - 8u, 32, palette::kPanelTint, 210);
        c.frame_rect(4, view_y_ + view_h_ - 34u, c.w - 8u, 32, palette::kMint);
        c.text(8, view_y_ + view_h_ - 30u, upper_str(cur.path.filename().string()).substr(0, 48), palette::kPaper);
        char meta[96];
        std::time_t tt = static_cast<std::time_t>(cur.mtime_sec);
        std::tm tm{};
        localtime_r(&tt, &tm);
        char datebuf[20]{};
        std::strftime(datebuf, sizeof(datebuf), "%Y-%m-%d %H:%M", &tm);
        if (cur_orig_w_ > 0 && cur_orig_h_ > 0) {
            std::snprintf(meta, sizeof(meta), "%uX%u  %lluKB  %s",
                          cur_orig_w_, cur_orig_h_,
                          static_cast<unsigned long long>(cur.size_bytes / 1024u), datebuf);
        } else {
            std::snprintf(meta, sizeof(meta), "%lluKB  %s",
                          static_cast<unsigned long long>(cur.size_bytes / 1024u), datebuf);
        }
        c.text(8, view_y_ + view_h_ - 17u, meta, palette::kMint);
    }

    // Bottom status + key strip (34 px)
    const uint32_t foot_y = view_y_ + view_h_;
    c.rect(0, foot_y, c.w, c.h - foot_y, pack565(14, 22, 32));
    c.rect(0, foot_y, c.w, 1, palette::kIdleBorder);

    std::string line1;
    if (confirm_delete_) {
        line1 = "X AGAIN TO DELETE  (ANY KEY CANCEL)";
    } else if (!status_.empty() && status_ != "READY") {
        line1 = status_;
    } else if (current()) {
        const char *ktag = (current()->kind == MediaKind::Video) ? "VIDEO" :
                           (current()->kind == MediaKind::Timelapse) ? "LAPSE" :
                           (current()->kind == MediaKind::Gif) ? "GIF" : "PHOTO";
        line1 = std::string(ktag) + "  " + std::to_string(current()->size_bytes / 1024u) + "KB  F CAT  I INFO";
    } else {
        line1 = "F CHANGE FILTER  0 BACK TO CAMERA";
    }
    c.text(5, foot_y + 4, line1.substr(0, 50), confirm_delete_ ? palette::kMagenta : palette::kPaper);

    const char *mid_btn = (current() && current()->kind != MediaKind::Photo)
                              ? (video_playing_ ? "5 STOP" : "5 PLAY")
                              : "I INFO";
    const std::array<const char *, 4> btns{"4 PREV", mid_btn, "6 NEXT", "X DEL"};
    const uint32_t bw = (c.w - 14u) / 4u;
    for (uint32_t i = 0; i < 4; ++i) {
        uint32_t bx = 4u + i * (bw + 2u);
        c.rect(bx, c.h - 16u, bw, 14, palette::kIdleFill);
        c.frame_rect(bx, c.h - 16u, bw, 14, palette::kIdleBorder);
        c.text(bx + 5, c.h - 12u, btns[i], palette::kMint);
    }
}

}  // namespace fb
