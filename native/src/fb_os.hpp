#pragma once
// FilmBox Native — RAII POSIX file descriptor, mmap, memory reclaim, and desktop helper guard.

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <csignal>
#include <cstdlib>
#include <dirent.h>
#include <fstream>
#include <malloc.h>
#include <mutex>
#include <set>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fb {

struct Fd {
    int n = -1;
    Fd() = default;
    explicit Fd(int v) : n(v) {}
    ~Fd() { reset(); }
    Fd(const Fd &) = delete;
    Fd &operator=(const Fd &) = delete;
    Fd(Fd &&o) noexcept : n(o.n) { o.n = -1; }
    Fd &operator=(Fd &&o) noexcept {
        if (this != &o) {
            reset();
            n = o.n;
            o.n = -1;
        }
        return *this;
    }
    void reset(int next = -1) noexcept {
#if !defined(_WIN32)
        if (n >= 0) ::close(n);
#endif
        n = next;
    }
    explicit operator bool() const noexcept { return n >= 0; }
};

#if !defined(_WIN32)
struct MmapRegion {
    void *base = MAP_FAILED;
    size_t map_size = 0;
    size_t delta = 0;
    size_t length = 0;
    int fd = -1;

    MmapRegion(int f, size_t offset, size_t len, int prot) : length(len), fd(f) {
        long page = ::sysconf(_SC_PAGESIZE);
        if (page <= 0 || len == 0 || offset == UINT32_MAX) {
            throw std::runtime_error("invalid mmap range");
        }
        delta = offset % static_cast<size_t>(page);
        map_size = delta + len;
        base = ::mmap(nullptr, map_size, prot, MAP_SHARED, fd, static_cast<off_t>(offset - delta));
        if (base == MAP_FAILED) {
            throw std::runtime_error(std::string("mmap failed: ") + std::strerror(errno));
        }
    }

    ~MmapRegion() {
        if (base != MAP_FAILED) ::munmap(base, map_size);
    }

    MmapRegion(const MmapRegion &) = delete;
    MmapRegion &operator=(const MmapRegion &) = delete;

    uint8_t *data() const noexcept { return static_cast<uint8_t *>(base) + delta; }
};

inline void reclaim_heap() noexcept {
    ::malloc_trim(0);
}

// Reversibly SIGSTOP same-user desktop helpers (`wf-panel-pi`, `pcmanfm --desktop`,
// and non-ancestor `M5CardputerZero-APPLaunch`) while FilmBox owns /dev/fb0,
// preventing background clock/panel repaints from flashing over /dev/fb0 during
// 8MP capture pauses (AGENTS.md §3.4). Restores ONLY PIDs we stopped via SIGCONT.
namespace desktop_detail {

inline std::mutex &held_mutex() {
    static std::mutex m;
    return m;
}

inline std::vector<pid_t> &held_pids() {
    static std::vector<pid_t> pids;
    return pids;
}

inline void resume_all_held() noexcept {
    std::lock_guard<std::mutex> lock(held_mutex());
    for (pid_t pid : held_pids()) {
        if (pid > 1) ::kill(pid, SIGCONT);
    }
    held_pids().clear();
}

inline std::set<pid_t> ancestor_pids() {
    std::set<pid_t> anc;
    pid_t cur = ::getpid();
    for (int depth = 0; depth < 32 && cur > 1; ++depth) {
        anc.insert(cur);
        std::ifstream st("/proc/" + std::to_string(cur) + "/status");
        std::string line;
        pid_t ppid = 0;
        while (std::getline(st, line)) {
            if (line.starts_with("PPid:")) {
                ppid = static_cast<pid_t>(std::strtol(line.c_str() + 5, nullptr, 10));
                break;
            }
        }
        if (ppid <= 1 || anc.count(ppid)) break;
        cur = ppid;
    }
    return anc;
}

inline bool is_process_stopped(pid_t pid) {
    std::ifstream st("/proc/" + std::to_string(pid) + "/status");
    std::string line;
    while (std::getline(st, line)) {
        if (line.starts_with("State:")) {
            for (size_t i = 6; i < line.size(); ++i) {
                char c = line[i];
                if (c == ' ' || c == '\t') continue;
                return c == 'T' || c == 't';
            }
        }
    }
    return false;
}

inline std::vector<std::string> read_cmdline(pid_t pid) {
    std::ifstream in("/proc/" + std::to_string(pid) + "/cmdline", std::ios::binary);
    if (!in) return {};
    std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::vector<std::string> args;
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t nul = raw.find('\0', pos);
        if (nul == std::string::npos) nul = raw.size();
        if (nul > pos) args.push_back(raw.substr(pos, nul - pos));
        pos = nul + 1;
    }
    return args;
}

}  // namespace desktop_detail

class DesktopGuard {
public:
    DesktopGuard() = default;
    ~DesktopGuard() { resume(); }
    DesktopGuard(const DesktopGuard &) = delete;
    DesktopGuard &operator=(const DesktopGuard &) = delete;

    std::vector<pid_t> suspend_helpers() {
        static bool registered = [] {
            std::atexit(desktop_detail::resume_all_held);
            return true;
        }();
        (void)registered;

        std::vector<pid_t> stopped;
        const uid_t my_uid = ::getuid();
        const auto ancestors = desktop_detail::ancestor_pids();

        DIR *dir = ::opendir("/proc");
        if (!dir) return stopped;

        while (dirent *ent = ::readdir(dir)) {
            if (!ent->d_name[0] || ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
            char *end = nullptr;
            long val = std::strtol(ent->d_name, &end, 10);
            if (!end || *end != '\0' || val <= 1) continue;
            pid_t pid = static_cast<pid_t>(val);
            if (ancestors.count(pid)) continue;

            std::string pdir = std::string("/proc/") + ent->d_name;
            struct stat st{};
            if (::stat(pdir.c_str(), &st) != 0 || st.st_uid != my_uid) continue;

            auto args = desktop_detail::read_cmdline(pid);
            if (args.empty()) continue;
            const std::string &cmd0 = args[0];
            size_t slash = cmd0.rfind('/');
            std::string base = (slash == std::string::npos) ? cmd0 : cmd0.substr(slash + 1);

            bool match = false;
            if (base == "wf-panel-pi") {
                match = true;
            } else if (base == "pcmanfm") {
                for (size_t i = 1; i < args.size(); ++i) {
                    if (args[i] == "--desktop") {
                        match = true;
                        break;
                    }
                }
            } else if (base == "M5CardputerZero-APPLaunch") {
                // Only reached when APPLaunch is NOT an ancestor (e.g. direct SSH run)
                match = true;
            }

            if (!match) continue;
            if (desktop_detail::is_process_stopped(pid)) continue;
            if (::kill(pid, SIGSTOP) == 0) {
                stopped.push_back(pid);
                std::lock_guard<std::mutex> lock(desktop_detail::held_mutex());
                desktop_detail::held_pids().push_back(pid);
            }
        }
        ::closedir(dir);
        return stopped;
    }

    void resume() noexcept {
        desktop_detail::resume_all_held();
    }
};
#endif

}  // namespace fb
