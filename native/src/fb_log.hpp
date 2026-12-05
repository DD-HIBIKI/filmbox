#pragma once
// FilmBox Native — structured camera.log & Linux memory/CMA telemetry.
// Format matches filmbox.py log_event():
//   YYYY-MM-DD HH:MM:SS.mmm [TAG] message | Free=.. Available=.. Cached=.. SwapFree=.. Dirty=.. CmaFree=..

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

namespace fb {

struct MemInfo {
    int free_mb = -1;
    int avail_mb = -1;
    int cached_mb = -1;
    int swap_free_mb = -1;
    int dirty_mb = -1;
    int cma_free_mb = -1;
    int cma_total_mb = -1;
};

inline MemInfo read_meminfo() {
    MemInfo m;
    std::ifstream in("/proc/meminfo");
    if (!in) return m;
    std::string key;
    long kb = 0;
    std::string unit;
    while (in >> key >> kb) {
        std::getline(in, unit);
        int mb = static_cast<int>(kb / 1024);
        if (key == "MemFree:") m.free_mb = mb;
        else if (key == "MemAvailable:") m.avail_mb = mb;
        else if (key == "Cached:") m.cached_mb = mb;
        else if (key == "SwapFree:") m.swap_free_mb = mb;
        else if (key == "Dirty:") m.dirty_mb = mb;
        else if (key == "CmaFree:") m.cma_free_mb = mb;
        else if (key == "CmaTotal:") m.cma_total_mb = mb;
    }
    return m;
}

inline int available_mb() {
    auto m = read_meminfo();
    return m.avail_mb >= 0 ? m.avail_mb : 256;
}

inline std::optional<int> cma_free_mb() {
    auto m = read_meminfo();
    if (m.cma_free_mb < 0) return std::nullopt;
    return m.cma_free_mb;
}

inline std::string mem_snapshot() {
    auto m = read_meminfo();
    std::ostringstream os;
    auto fmt = [&](const char *label, int val) {
        os << label << "=";
        if (val >= 0) os << val << "MB";
        else os << "n/a";
    };
    fmt("Free", m.free_mb);
    os << " ";
    fmt("Available", m.avail_mb);
    os << " ";
    fmt("Cached", m.cached_mb);
    os << " ";
    fmt("SwapFree", m.swap_free_mb);
    os << " ";
    fmt("Dirty", m.dirty_mb);
    os << " ";
    fmt("CmaFree", m.cma_free_mb);
    return os.str();
}

inline int proc_peak_rss_mb() {
    std::ifstream in("/proc/self/status");
    std::string line;
    while (std::getline(in, line)) {
        if (line.starts_with("VmHWM:")) {
            long kb = 0;
            if (std::sscanf(line.c_str() + 6, "%ld", &kb) == 1) {
                return static_cast<int>(kb / 1024);
            }
        }
    }
    return -1;
}

inline std::string proc_mem_str() {
    int rss = -1, anon = -1, hwm = -1;
    std::ifstream in("/proc/self/status");
    std::string line;
    while (std::getline(in, line)) {
        if (line.starts_with("VmRSS:")) {
            long kb = 0;
            if (std::sscanf(line.c_str() + 6, "%ld", &kb) == 1) rss = static_cast<int>(kb / 1024);
        } else if (line.starts_with("RssAnon:")) {
            long kb = 0;
            if (std::sscanf(line.c_str() + 8, "%ld", &kb) == 1) anon = static_cast<int>(kb / 1024);
        } else if (line.starts_with("VmHWM:")) {
            long kb = 0;
            if (std::sscanf(line.c_str() + 6, "%ld", &kb) == 1) hwm = static_cast<int>(kb / 1024);
        }
    }
    if (rss < 0) return "rss=n/a";
    std::string out = "rss=" + std::to_string(rss) + "MB";
    if (anon >= 0) out += "(anon=" + std::to_string(anon) + "MB)";
    if (hwm >= 0) out += " hwm=" + std::to_string(hwm) + "MB";
    return out;
}

inline std::string timestamp_compact() {
    using namespace std::chrono;
    auto now = system_clock::now();
    auto ms_part = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;
    std::time_t tt = system_clock::to_time_t(now);
    std::tm tm{};
#if defined(_WIN32)
    localtime_s(&tm, &tt);
#else
    localtime_r(&tt, &tm);
#endif
    char buf[80];
    std::snprintf(buf, sizeof(buf), "%04d%02d%02d_%02d%02d%02d_%03d",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec,
                  static_cast<int>(ms_part.count()));
    return buf;
}

inline std::string timestamp_iso_ms() {
    using namespace std::chrono;
    auto now = system_clock::now();
    auto ms_part = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;
    std::time_t tt = system_clock::to_time_t(now);
    std::tm tm{};
#if defined(_WIN32)
    localtime_s(&tm, &tt);
#else
    localtime_r(&tt, &tm);
#endif
    char buf[80];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d.%03d",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec,
                  static_cast<int>(ms_part.count()));
    return buf;
}

inline std::filesystem::path default_log_path() {
    if (const char *env = std::getenv("FILMBOX_LOG"); env && *env) {
        return std::filesystem::path(env);
    }
    const char *home = std::getenv("HOME");
    std::filesystem::path base = (home && *home) ? std::filesystem::path(home) : std::filesystem::path(".");
    return base / ".local" / "state" / "filmbox" / "camera.log";
}

class Logger {
public:
    static Logger &instance() {
        static Logger inst;
        return inst;
    }

    void set_path(const std::filesystem::path &p) {
        std::lock_guard<std::mutex> lock(mu_);
        path_ = p;
    }

    std::filesystem::path path() const {
        std::lock_guard<std::mutex> lock(mu_);
        return path_.empty() ? default_log_path() : path_;
    }

    void event(std::string_view tag, std::string_view msg) {
        std::lock_guard<std::mutex> lock(mu_);
        namespace fs = std::filesystem;
        fs::path p = path_.empty() ? default_log_path() : path_;
        std::error_code ec;
        if (!p.parent_path().empty()) {
            fs::create_directories(p.parent_path(), ec);
        }
        constexpr std::uintmax_t kMaxBytes = 512 * 1024;
        if (fs::exists(p, ec) && fs::file_size(p, ec) > kMaxBytes) {
            fs::path rotated = p;
            rotated += ".1";
            fs::rename(p, rotated, ec);
        }
        std::ofstream out(p, std::ios::binary | std::ios::app);
        if (!out) return;
        out << timestamp_iso_ms() << " [" << tag << "] " << msg << "\n";
        out.flush();
    }

private:
    mutable std::mutex mu_;
    std::filesystem::path path_;
};

inline void log_event(std::string_view tag, std::string_view msg) {
    Logger::instance().event(tag, msg);
}

}  // namespace fb
