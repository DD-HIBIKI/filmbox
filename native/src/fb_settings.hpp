#pragma once
// FilmBox Native — 100% compatible ~/.config/filmbox/settings.json,
// ~/Pictures/FilmBox/ media layout, .cube LUT discovery, and tuning file resolution.
// Zero external JSON library dependencies.

#include "fb_log.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fb {

struct ResolutionPreset {
    uint32_t w;
    uint32_t h;
    const char *label;
};

inline constexpr std::array<ResolutionPreset, 4> kResolutions{{
    {3280, 2464, "8MP"},
    {1920, 1080, "1080P"},
    {1640, 1232, "2MP"},
    {640, 480, "VGA"},
}};

struct VideoPreset {
    uint32_t w;
    uint32_t h;
    uint32_t fps;
    uint32_t bitrate;
    const char *label;
};

inline constexpr std::array<VideoPreset, 4> kVideos{{
    {1280, 960, 30, 8000000, "WIDE 960P"},
    {1440, 1080, 30, 12000000, "WIDE 1080P"},
    {1280, 720, 30, 8000000, "16:9 720P"},
    {640, 480, 30, 4000000, "WIDE 480P"},
}};

inline constexpr std::array<int, 7> kTimelapseIntervals{2, 5, 10, 30, 60, 300, 1800};
inline constexpr std::array<int, 6> kPreviewFpsChoices{12, 15, 20, 24, 25, 30};
inline constexpr std::array<double, 4> kZoomChoices{1.0, 1.5, 2.0, 3.0};
inline constexpr std::array<double, 4> kColourFixSkyLift{0.00, 0.12, 0.20, 0.28};
inline constexpr std::array<int, 5> kQuickReviewMsChoices{500, 1000, 1500, 2000, 3000};
inline constexpr std::array<double, 13> kEvChoices{
    -2.0, -5.0 / 3.0, -4.0 / 3.0, -1.0, -2.0 / 3.0, -1.0 / 3.0,
    0.0,
    1.0 / 3.0, 2.0 / 3.0, 1.0, 4.0 / 3.0, 5.0 / 3.0, 2.0
};
inline constexpr size_t kEvZeroIndex = kEvChoices.size() / 2u;  // 6 (0.0 EV)

// Snap any finite EV in [-2.0, +2.0] to the nearest 1/3 EV index (symmetric for legacy ±0.5/±1.5 and ±0.33/±0.67).
inline size_t nearest_ev_index(double ev) noexcept {
    if (!std::isfinite(ev)) return kEvZeroIndex;
    const double clamped = std::clamp(ev, kEvChoices.front(), kEvChoices.back());
    const int steps = static_cast<int>(std::lround(clamped * 3.0));
    const int idx = std::clamp(static_cast<int>(kEvZeroIndex) + steps,
                               0, static_cast<int>(kEvChoices.size()) - 1);
    return static_cast<size_t>(idx);
}

inline double snap_ev_choice(double ev) noexcept {
    return kEvChoices[nearest_ev_index(ev)];
}
inline constexpr std::array<const char *, 6> kWbModeNames{
    "AUTO", "DAYLIGHT", "CLOUDY", "TUNGSTEN", "FLUOR", "INDOOR"
};
inline constexpr std::array<const char *, 6> kWbModeShort{
    "AWB", "DAY", "CLD", "TNG", "FLR", "IND"
};
inline constexpr int kWbShiftMin = -4;
inline constexpr int kWbShiftMax = 4;
inline constexpr int kRollCapacity = 36;

inline std::string format_ev_value(double ev) {
    char buf[16];
    if (std::abs(ev) < 0.05) return "0.0";
    std::snprintf(buf, sizeof(buf), "%+.1f", ev);
    return buf;
}

inline std::string format_wb_shift_axis(int shift, char axis) {
    int clamped = std::clamp(shift, kWbShiftMin, kWbShiftMax);
    if (clamped == 0) return "0";
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%c%+d", axis, clamped);
    return buf;
}

inline constexpr std::array<const char *, 1> kBaseFilters{
    "NORMAL"
};

inline constexpr std::string_view kLutPrefix = "LUT:";

struct LutEntry {
    std::string stem;
    std::filesystem::path path;
};

inline std::filesystem::path user_home() {
    const char *h = std::getenv("HOME");
    return (h && *h) ? std::filesystem::path(h) : std::filesystem::path(".");
}

inline std::filesystem::path default_config_path() {
    return user_home() / ".config" / "filmbox" / "settings.json";
}

inline std::filesystem::path default_media_root() {
    return user_home() / "Pictures" / "FilmBox";
}

inline std::vector<std::filesystem::path> lut_search_dirs(const std::filesystem::path &exe_dir = {}) {
    std::vector<std::filesystem::path> dirs;
    dirs.push_back(user_home() / ".config" / "filmbox" / "luts");
    dirs.emplace_back("/usr/share/filmbox/luts");
    if (!exe_dir.empty()) {
        dirs.push_back(exe_dir / "luts");
        dirs.push_back(exe_dir.parent_path() / "luts");
        dirs.push_back(exe_dir.parent_path().parent_path() / "luts");
    }
    return dirs;
}

inline std::vector<LutEntry> discover_luts(const std::filesystem::path &exe_dir = {}) {
    namespace fs = std::filesystem;
    std::map<std::string, fs::path> found;
    for (const auto &dir : lut_search_dirs(exe_dir)) {
        std::error_code ec;
        if (!fs::is_directory(dir, ec)) continue;
        for (const auto &entry : fs::directory_iterator(dir, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            if (entry.path().extension() == ".cube") {
                std::string stem = entry.path().stem().string();
                found.try_emplace(stem, entry.path());
            }
        }
    }
    std::vector<LutEntry> out;
    out.reserve(found.size());
    for (auto &[stem, path] : found) {
        out.push_back({stem, path});
    }
    return out;
}

inline std::vector<std::string> build_filter_list(const std::vector<LutEntry> &luts) {
    std::vector<std::string> list;
    list.reserve(kBaseFilters.size() + luts.size());
    for (const char *f : kBaseFilters) list.emplace_back(f);
    for (const auto &lut : luts) list.push_back(std::string(kLutPrefix) + lut.stem);
    return list;
}

// Human-friendly uppercase display label for a filter/LUT name.
inline std::string format_filter_label(std::string_view filter) {
    std::string s(filter);
    if (filter.starts_with(kLutPrefix)) {
        s = std::string(filter.substr(kLutPrefix.size()));
        if (s == "p_cn_abpy") return "CLASSIC NEG";
        if (s == "p_nn_abpy") return "NOSTALGIC NEG";
        if (s == "p_bb_abpy") return "BLEACH BYPASS";
        for (const char *pfx : {"fuji_", "kodak_", "ilford_", "look_", "hasselblad_"}) {
            if (s.starts_with(pfx)) {
                if (std::string_view(pfx) == "look_") s = s.substr(5);
                break;
            }
        }
        for (char &c : s) {
            if (c == '_' || c == '-') c = ' ';
            else c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
    }
    return s;
}

struct Settings {
    bool sound = true;
    std::string filter = "NORMAL";
    int resolution = 0;           // 0=8MP, 1=1080P, 2=2MP, 3=VGA
    int video = 0;                // 0..3
    int rotation = 180;           // 0 or 180
    int preview_fps = 25;         // 12,15,20,24,25,30
    int timelapse_interval = 1;   // index into kTimelapseIntervals
    bool lut_full_res = true;       // non-negotiable default
    bool clean_ui = false;
    std::string ui_view = "sublcd"; // "sublcd" (Option C default) | "ovf" (Option B via T key)
    double zoom = 1.0;              // 1.0, 1.5, 2.0, 3.0
    int colour_fix = 2;             // 0=OFF, 1=LOW, 2=MED(default), 3=HIGH
    std::string render = "auto";    // "auto" | "gpu" | "cpu" (Phase 2 §4)
    bool date_stamp = true;         // Analog orange-red Quartz Date Stamp (default ON)
    bool date_stamp_hdr_glow = false;  // Let Quartz Date glow in Ultra HDR Gain Map (default OFF = crisp SDR)
    int roll_number = 1;            // Current 35mm film roll number (#01, #02, ...)
    int roll_exp = 0;               // Exposures shot on current roll (0..36)
    bool quick_review = true;       // Post-shot developed photo review (default ON)
    int quick_review_ms = 1000;     // Quick Review duration in ms (default 1000 = 1.0s)
    std::string view_framing = "full43";  // "full43" (true 4:3 full FOV) | "wide" (320x170 fill)
    double ev = 0.0;                // Exposure compensation (-2.0..+2.0 EV in 1/3 EV steps)
    int wb_mode = 0;                // 0=AUTO, 1=DAYLIGHT, 2=CLOUDY, 3=TUNGSTEN, 4=FLUOR, 5=INDOOR
    int wb_shift_r = 0;             // Fujifilm Red-Cyan WB shift (-4..+4)
    int wb_shift_b = 0;             // Fujifilm Blue-Amber WB shift (-4..+4)
    bool ultra_hdr = true;          // iPhone/Android ISO 21496-1 Ultra HDR Gain Map JPEG (default ON)
    bool level_guide = false;       // Dual-axis electronic level overlay (default OFF)
    double level_roll_offset = 0.0; // Reserved roll zero-calibration offset in degrees (-15..+15)
    double level_pitch_offset = 0.0; // Reserved pitch zero-calibration offset in degrees (-15..+15)

    // Unknown top-level JSON fields preserved raw so forward/backward compat never drops user keys.
    std::map<std::string, std::string> extra_raw_json;

    const ResolutionPreset &res_preset() const {
        return kResolutions[static_cast<size_t>(std::clamp(resolution, 0, static_cast<int>(kResolutions.size()) - 1))];
    }
    const VideoPreset &video_preset() const {
        return kVideos[static_cast<size_t>(std::clamp(video, 0, static_cast<int>(kVideos.size()) - 1))];
    }
    bool is_lut_filter() const { return filter.starts_with(kLutPrefix); }
};

// Minimal strict-enough JSON parser for flat settings.json objects (preserves unknown values).
namespace json_detail {

inline void skip_ws(std::string_view s, size_t &i) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
}

inline std::optional<std::string> parse_string(std::string_view s, size_t &i) {
    skip_ws(s, i);
    if (i >= s.size() || s[i] != '"') return std::nullopt;
    ++i;
    std::string out;
    while (i < s.size()) {
        char c = s[i++];
        if (c == '"') return out;
        if (c == '\\') {
            if (i >= s.size()) return std::nullopt;
            char esc = s[i++];
            switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    if (i + 4 > s.size()) return std::nullopt;
                    unsigned cp = 0;
                    for (int k = 0; k < 4; ++k) {
                        char h = s[i++];
                        cp <<= 4;
                        if (h >= '0' && h <= '9') cp |= static_cast<unsigned>(h - '0');
                        else if (h >= 'a' && h <= 'f') cp |= static_cast<unsigned>(10 + h - 'a');
                        else if (h >= 'A' && h <= 'F') cp |= static_cast<unsigned>(10 + h - 'A');
                        else return std::nullopt;
                    }
                    if (cp < 0x80) out.push_back(static_cast<char>(cp));
                    else out.push_back('?');
                    break;
                }
                default: return std::nullopt;
            }
        } else {
            out.push_back(c);
        }
    }
    return std::nullopt;
}

inline bool skip_value(std::string_view s, size_t &i) {
    skip_ws(s, i);
    if (i >= s.size()) return false;
    char c = s[i];
    if (c == '"') return parse_string(s, i).has_value();
    if (c == '{' || c == '[') {
        char close = (c == '{') ? '}' : ']';
        int depth = 1;
        ++i;
        while (i < s.size() && depth > 0) {
            if (s[i] == '"') {
                if (!parse_string(s, i)) return false;
                continue;
            }
            if (s[i] == c) ++depth;
            else if (s[i] == close) --depth;
            ++i;
        }
        return depth == 0;
    }
    size_t start = i;
    while (i < s.size() && s[i] != ',' && s[i] != '}' && s[i] != ']' &&
           s[i] != ' ' && s[i] != '\t' && s[i] != '\r' && s[i] != '\n') {
        ++i;
    }
    return i > start;
}

inline std::optional<std::map<std::string, std::string>> parse_top_object(std::string_view s) {
    size_t i = 0;
    skip_ws(s, i);
    if (i >= s.size() || s[i] != '{') return std::nullopt;
    ++i;
    std::map<std::string, std::string> kv;
    skip_ws(s, i);
    if (i < s.size() && s[i] == '}') return kv;
    while (i < s.size()) {
        auto key = parse_string(s, i);
        if (!key) return std::nullopt;
        skip_ws(s, i);
        if (i >= s.size() || s[i] != ':') return std::nullopt;
        ++i;
        skip_ws(s, i);
        size_t v_start = i;
        if (!skip_value(s, i)) return std::nullopt;
        size_t v_end = i;
        while (v_end > v_start &&
               (s[v_end - 1] == ' ' || s[v_end - 1] == '\t' || s[v_end - 1] == '\r' || s[v_end - 1] == '\n')) {
            --v_end;
        }
        kv[*key] = std::string(s.substr(v_start, v_end - v_start));
        skip_ws(s, i);
        if (i >= s.size()) return std::nullopt;
        if (s[i] == '}') return kv;
        if (s[i] != ',') return std::nullopt;
        ++i;
    }
    return std::nullopt;
}

inline std::string escape_json_string(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out.push_back(c); break;
        }
    }
    out.push_back('"');
    return out;
}

inline std::optional<bool> parse_bool(std::string_view raw) {
    if (raw == "true") return true;
    if (raw == "false") return false;
    // Match filmbox.py lines 400-402: numeric fallback for corrupted bools
    char *end = nullptr;
    std::string tmp(raw);
    double v = std::strtod(tmp.c_str(), &end);
    if (end && *end == '\0' && end != tmp.c_str()) return v != 0.0;
    return std::nullopt;
}

inline std::optional<int> parse_strict_int(std::string_view raw) {
    if (raw.empty() || raw == "true" || raw == "false" || raw.front() == '"') return std::nullopt;
    if (raw.find('.') != std::string_view::npos || raw.find('e') != std::string_view::npos ||
        raw.find('E') != std::string_view::npos) {
        return std::nullopt;
    }
    char *end = nullptr;
    std::string tmp(raw);
    long v = std::strtol(tmp.c_str(), &end, 10);
    if (!end || *end != '\0' || end == tmp.c_str()) return std::nullopt;
    return static_cast<int>(v);
}

inline std::optional<double> parse_strict_double(std::string_view raw) {
    if (raw.empty() || raw == "true" || raw == "false" || raw.front() == '"') return std::nullopt;
    char *end = nullptr;
    std::string tmp(raw);
    double v = std::strtod(tmp.c_str(), &end);
    if (!end || *end != '\0' || end == tmp.c_str() || !std::isfinite(v)) return std::nullopt;
    return v;
}

}  // namespace json_detail

inline Settings parse_settings_json(std::string_view json_text,
                                    const std::vector<std::string> &valid_filters) {
    Settings s;
    auto obj = json_detail::parse_top_object(json_text);
    if (!obj) return s;

    for (const auto &[k, raw] : *obj) {
        if (k == "sound") {
            if (auto b = json_detail::parse_bool(raw)) s.sound = *b;
        } else if (k == "lut_full_res") {
            if (auto b = json_detail::parse_bool(raw)) s.lut_full_res = *b;
        } else if (k == "clean_ui") {
            if (auto b = json_detail::parse_bool(raw)) s.clean_ui = *b;
        } else if (k == "filter") {
            size_t idx = 0;
            if (auto sv = json_detail::parse_string(raw, idx)) {
                if (valid_filters.empty() ||
                    std::find(valid_filters.begin(), valid_filters.end(), *sv) != valid_filters.end()) {
                    s.filter = *sv;
                }
            }
        } else if (k == "resolution") {
            if (auto n = json_detail::parse_strict_int(raw);
                n && *n >= 0 && *n < static_cast<int>(kResolutions.size())) {
                s.resolution = *n;
            }
        } else if (k == "video") {
            if (auto n = json_detail::parse_strict_int(raw);
                n && *n >= 0 && *n < static_cast<int>(kVideos.size())) {
                s.video = *n;
            }
        } else if (k == "rotation") {
            if (auto n = json_detail::parse_strict_int(raw); n && (*n == 0 || *n == 180)) {
                s.rotation = *n;
            }
        } else if (k == "preview_fps") {
            if (auto n = json_detail::parse_strict_int(raw);
                n && std::find(kPreviewFpsChoices.begin(), kPreviewFpsChoices.end(), *n) != kPreviewFpsChoices.end()) {
                s.preview_fps = *n;
            }
        } else if (k == "timelapse_interval") {
            if (auto n = json_detail::parse_strict_int(raw);
                n && *n >= 0 && *n < static_cast<int>(kTimelapseIntervals.size())) {
                s.timelapse_interval = *n;
            }
        } else if (k == "colour_fix") {
            if (auto n = json_detail::parse_strict_int(raw);
                n && *n >= 0 && *n < static_cast<int>(kColourFixSkyLift.size())) {
                s.colour_fix = *n;
            }
        } else if (k == "zoom") {
            if (auto z = json_detail::parse_strict_double(raw)) {
                for (double allowed : kZoomChoices) {
                    if (std::abs(*z - allowed) < 1e-4) {
                        s.zoom = allowed;
                        break;
                    }
                }
            }
        } else if (k == "render") {
            size_t idx = 0;
            if (auto sv = json_detail::parse_string(raw, idx);
                sv && (*sv == "auto" || *sv == "gpu" || *sv == "cpu")) {
                s.render = *sv;
            }
        } else if (k == "ui_view") {
            size_t idx = 0;
            if (auto sv = json_detail::parse_string(raw, idx);
                sv && (*sv == "sublcd" || *sv == "ovf")) {
                s.ui_view = *sv;
            }
        } else if (k == "date_stamp") {
            if (auto b = json_detail::parse_bool(raw)) s.date_stamp = *b;
        } else if (k == "date_stamp_hdr_glow") {
            if (auto b = json_detail::parse_bool(raw)) s.date_stamp_hdr_glow = *b;
        } else if (k == "roll_number") {
            if (auto n = json_detail::parse_strict_int(raw); n && *n >= 1 && *n <= 999) {
                s.roll_number = *n;
            }
        } else if (k == "roll_exp") {
            if (auto n = json_detail::parse_strict_int(raw); n && *n >= 0 && *n <= kRollCapacity) {
                s.roll_exp = *n;
            }
        } else if (k == "quick_review") {
            if (auto b = json_detail::parse_bool(raw)) s.quick_review = *b;
        } else if (k == "quick_review_ms") {
            if (auto n = json_detail::parse_strict_int(raw);
                n && std::find(kQuickReviewMsChoices.begin(), kQuickReviewMsChoices.end(), *n) != kQuickReviewMsChoices.end()) {
                s.quick_review_ms = *n;
            }
        } else if (k == "view_framing") {
            size_t idx = 0;
            if (auto sv = json_detail::parse_string(raw, idx);
                sv && (*sv == "full43" || *sv == "wide")) {
                s.view_framing = *sv;
            }
        } else if (k == "ev") {
            if (auto v = json_detail::parse_strict_double(raw); v && *v >= -2.05 && *v <= 2.05) {
                s.ev = snap_ev_choice(*v);
            }
        } else if (k == "wb_mode") {
            if (auto n = json_detail::parse_strict_int(raw);
                n && *n >= 0 && *n < static_cast<int>(kWbModeNames.size())) {
                s.wb_mode = *n;
            }
        } else if (k == "wb_shift_r") {
            if (auto n = json_detail::parse_strict_int(raw);
                n && *n >= kWbShiftMin && *n <= kWbShiftMax) {
                s.wb_shift_r = *n;
            }
        } else if (k == "wb_shift_b") {
            if (auto n = json_detail::parse_strict_int(raw);
                n && *n >= kWbShiftMin && *n <= kWbShiftMax) {
                s.wb_shift_b = *n;
            }
        } else if (k == "ultra_hdr") {
            if (auto b = json_detail::parse_bool(raw)) s.ultra_hdr = *b;
        } else if (k == "level_guide") {
            if (auto b = json_detail::parse_bool(raw)) s.level_guide = *b;
        } else if (k == "level_roll_offset") {
            if (auto v = json_detail::parse_strict_double(raw); v && *v >= -15.0 && *v <= 15.0) {
                s.level_roll_offset = *v;
            }
        } else if (k == "level_pitch_offset") {
            if (auto v = json_detail::parse_strict_double(raw); v && *v >= -15.0 && *v <= 15.0) {
                s.level_pitch_offset = *v;
            }
        } else {
            s.extra_raw_json[k] = raw;
        }
    }
    return s;
}

inline std::string serialize_settings_json(const Settings &s) {
    auto fmt_zoom = [](double z) -> std::string {
        char buf[32];
        if (std::abs(z - std::round(z)) < 1e-4) {
            std::snprintf(buf, sizeof(buf), "%.1f", z);
        } else {
            std::snprintf(buf, sizeof(buf), "%g", z);
        }
        return buf;
    };

    auto fmt_ev = [](double v) -> std::string {
        char buf[32];
        const double snapped = snap_ev_choice(v);
        if (std::abs(snapped - std::round(snapped)) < 1e-4) {
            std::snprintf(buf, sizeof(buf), "%.1f", std::abs(snapped) < 1e-4 ? 0.0 : snapped);
        } else {
            std::snprintf(buf, sizeof(buf), "%.2f", snapped);
        }
        return buf;
    };

    std::ostringstream os;
    os << "{\n";
    os << "  \"sound\": " << (s.sound ? "true" : "false") << ",\n";
    os << "  \"filter\": " << json_detail::escape_json_string(s.filter) << ",\n";
    os << "  \"resolution\": " << s.resolution << ",\n";
    os << "  \"video\": " << s.video << ",\n";
    os << "  \"rotation\": " << s.rotation << ",\n";
    os << "  \"preview_fps\": " << s.preview_fps << ",\n";
    os << "  \"timelapse_interval\": " << s.timelapse_interval << ",\n";
    os << "  \"lut_full_res\": " << (s.lut_full_res ? "true" : "false") << ",\n";
    os << "  \"clean_ui\": " << (s.clean_ui ? "true" : "false") << ",\n";
    os << "  \"zoom\": " << fmt_zoom(s.zoom) << ",\n";
    os << "  \"colour_fix\": " << s.colour_fix << ",\n";
    os << "  \"render\": " << json_detail::escape_json_string(s.render) << ",\n";
    os << "  \"ui_view\": " << json_detail::escape_json_string(s.ui_view) << ",\n";
    os << "  \"date_stamp\": " << (s.date_stamp ? "true" : "false") << ",\n";
    os << "  \"date_stamp_hdr_glow\": " << (s.date_stamp_hdr_glow ? "true" : "false") << ",\n";
    os << "  \"roll_number\": " << s.roll_number << ",\n";
    os << "  \"roll_exp\": " << s.roll_exp << ",\n";
    os << "  \"quick_review\": " << (s.quick_review ? "true" : "false") << ",\n";
    os << "  \"quick_review_ms\": " << s.quick_review_ms << ",\n";
    os << "  \"view_framing\": " << json_detail::escape_json_string(s.view_framing) << ",\n";
    os << "  \"ev\": " << fmt_ev(s.ev) << ",\n";
    os << "  \"wb_mode\": " << s.wb_mode << ",\n";
    os << "  \"wb_shift_r\": " << s.wb_shift_r << ",\n";
    os << "  \"wb_shift_b\": " << s.wb_shift_b << ",\n";
    os << "  \"ultra_hdr\": " << (s.ultra_hdr ? "true" : "false") << ",\n";
    os << "  \"level_guide\": " << (s.level_guide ? "true" : "false") << ",\n";
    os << "  \"level_roll_offset\": " << fmt_zoom(s.level_roll_offset) << ",\n";
    os << "  \"level_pitch_offset\": " << fmt_zoom(s.level_pitch_offset);
    for (const auto &[k, raw] : s.extra_raw_json) {
        os << ",\n  " << json_detail::escape_json_string(k) << ": " << raw;
    }
    os << "\n}\n";
    return os.str();
}

inline Settings load_settings(const std::filesystem::path &path,
                              const std::vector<std::string> &valid_filters) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return Settings{};
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return parse_settings_json(text, valid_filters);
}

// Atomic settings save (mkstemp + fsync + rename + dir fsync). Returns false if unchanged.
inline bool save_settings(const std::filesystem::path &path, const Settings &s) {
    namespace fs = std::filesystem;
    std::string text = serialize_settings_json(s);
    {
        std::ifstream existing(path, std::ios::binary);
        if (existing) {
            std::string cur((std::istreambuf_iterator<char>(existing)), std::istreambuf_iterator<char>());
            if (cur == text) return false;
        }
    }
    if (!path.parent_path().empty()) {
        fs::create_directories(path.parent_path());
    }
#if defined(_WIN32)
    fs::path tmp = path;
    tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) throw std::runtime_error("failed to open temp settings file");
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!out) throw std::runtime_error("failed to write temp settings file");
    }
    fs::rename(tmp, path);
#else
    std::string tmpl = (path.parent_path() / ("." + path.filename().string() + ".tmp.XXXXXX")).string();
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    int fd = ::mkstemp(buf.data());
    if (fd < 0) throw std::runtime_error("mkstemp failed for settings.json");
    size_t written = 0;
    while (written < text.size()) {
        ssize_t n = ::write(fd, text.data() + written, text.size() - written);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        written += static_cast<size_t>(n);
    }
    (void)::fchmod(fd, 0644);
    int sync_rc = ::fsync(fd);
    int close_rc = ::close(fd);
    if (written != text.size() || sync_rc < 0 || close_rc < 0 ||
        ::rename(buf.data(), path.c_str()) < 0) {
        ::unlink(buf.data());
        throw std::runtime_error("atomic save failed for settings.json");
    }
    if (!path.parent_path().empty()) {
        int dfd = ::open(path.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dfd >= 0) {
            ::fsync(dfd);
            ::close(dfd);
        }
    }
#endif
    return true;
}

// Reserve FilmBox-compatible photo path: <root>/Photos/cyber_YYYYMMDD_HHMMSS_mmm_8mp.jpg
inline std::filesystem::path reserve_photo_path(const std::filesystem::path &media_root,
                                                bool is_8mp,
                                                std::string_view ext = "jpg") {
    namespace fs = std::filesystem;
    fs::path dir = media_root / "Photos";
    fs::create_directories(dir);
    std::string stamp = timestamp_compact();
    const char *kind = is_8mp ? "8mp" : "photo";
    fs::path candidate = dir / ("cyber_" + stamp + "_" + kind + "." + std::string(ext));
    for (int i = 1; fs::exists(candidate) && i < 1000; ++i) {
        candidate = dir / ("cyber_" + stamp + "_" + std::to_string(i) + "_" + kind + "." + std::string(ext));
    }
    return candidate;
}

// Resolve custom VC4 IMX219 libcamera tuning file with safe JSON validation fallback.
// Mirrors resolve_tuning_file() in filmbox.py:311-352.
inline std::optional<std::filesystem::path> resolve_tuning_file(const std::filesystem::path &exe_dir = {}) {
    namespace fs = std::filesystem;
    auto lower_eq = [](std::string s, std::initializer_list<const char *> vals) {
        for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        for (const char *v : vals) if (s == v) return true;
        return false;
    };

    std::vector<fs::path> candidates;
    if (const char *env_fb = std::getenv("FILMBOX_TUNING_FILE"); env_fb && *env_fb) {
        if (lower_eq(env_fb, {"0", "off", "none", "default"})) return std::nullopt;
        candidates.emplace_back(env_fb);
    }
    if (const char *env_lc = std::getenv("LIBCAMERA_RPI_TUNING_FILE"); env_lc && *env_lc) {
        candidates.emplace_back(env_lc);
    }
    candidates.push_back(user_home() / ".config" / "filmbox" / "imx219.json");
    if (!exe_dir.empty()) {
        candidates.push_back(exe_dir / "tuning" / "imx219.json");
        candidates.push_back(exe_dir / "imx219.json");
        candidates.push_back(exe_dir.parent_path() / "imx219.json");
    }
    candidates.emplace_back("/usr/share/filmbox/imx219.json");

    for (const auto &cand : candidates) {
        std::error_code ec;
        if (!fs::is_regular_file(cand, ec)) continue;
        std::ifstream in(cand, std::ios::binary);
        if (!in) continue;
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (json_detail::parse_top_object(text).has_value()) {
            return cand;
        }
        log_event("TUNING", "ignored malformed JSON: " + cand.string());
    }
    return std::nullopt;
}

}  // namespace fb
