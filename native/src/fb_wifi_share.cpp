#include "fb_wifi_share.hpp"
#include "fb_gallery.hpp"
#include "fb_jpeg.hpp"
#include <charconv>
#include <chrono>
#include <cctype>
#include "fb_log.hpp"
#include "fb_lut.hpp"
#include "fb_pair_crypto.hpp"
#include "fb_settings.hpp"
#include "fb_ui.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <random>
#include <sstream>
#include <vector>

namespace fb {

namespace {

std::string generate_token(size_t len = 12) {
    static constexpr char kAlpha[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out(len, 'A');
    std::vector<uint8_t> raw(len);
    int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    bool got = false;
    if (fd >= 0) {
        got = (::read(fd, raw.data(), len) == static_cast<ssize_t>(len));
        ::close(fd);
    }
    if (!got) {
        std::random_device rd;
        for (size_t i = 0; i < len; ++i) raw[i] = static_cast<uint8_t>(rd());
    }
    for (size_t i = 0; i < len; ++i) out[i] = kAlpha[raw[i] & 63u];
    return out;
}

void fill_random_bytes(uint8_t *dst, size_t len) {
    int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    bool got = false;
    if (fd >= 0) {
        got = (::read(fd, dst, len) == static_cast<ssize_t>(len));
        ::close(fd);
    }
    if (!got) {
        std::random_device rd;
        for (size_t i = 0; i < len; ++i) dst[i] = static_cast<uint8_t>(rd() & 0xFFu);
    }
}

bool is_pair_peer(int client_fd) noexcept {
    sockaddr_in peer{};
    socklen_t plen = sizeof(peer);
    if (::getpeername(client_fd, reinterpret_cast<sockaddr *>(&peer), &plen) != 0 ||
        peer.sin_family != AF_INET) {
        return false;
    }
    const uint32_t ip = ntohl(peer.sin_addr.s_addr);
    // Only accept pairing requests from the dedicated pairing AP subnet 10.77.54.0/24.
    if ((ip & 0xFFFFFF00u) == 0x0A4D3600u) return true;
    if (ip == 0x7F000001u) {
        const char *allow = std::getenv("FILMBOX_ALLOW_LOOPBACK_PAIR");
        return allow && allow[0] == '1';
    }
    return false;
}

// Also embedded in URLs, cookies and JS literals.
bool valid_token_text(std::string_view text) {
    return !text.empty() && text.size() <= 64 &&
           text.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.~") ==
               std::string_view::npos;
}

std::string share_token() {
    if (const char *env = std::getenv("FILMBOX_SHARE_TOKEN"); env && valid_token_text(env)) return env;
    const auto file = default_config_path().parent_path() / "share_token";
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    auto key = generate_token(16);
    int fd = ::open(file.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd >= 0) {
        bool ok = ::write(fd, key.data(), key.size()) == static_cast<ssize_t>(key.size());
        if (::close(fd) != 0) ok = false;
        if (ok) return key;
        ::unlink(file.c_str());
    } else if (errno == EEXIST) {
        fd = ::open(file.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd >= 0) {
            struct stat st{};
            char buf[67];
            if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == ::geteuid() &&
                st.st_nlink == 1 && ::fchmod(fd, 0600) == 0) {
                ssize_t n = ::read(fd, buf, sizeof(buf));
                if (n > 0 && n == st.st_size) {
                    std::string token(buf, static_cast<size_t>(n));
                    while (!token.empty() && (token.back() == '\n' || token.back() == '\r')) token.pop_back();
                    if (valid_token_text(token)) {
                        ::close(fd);
                        return token;
                    }
                }
            }
            ::close(fd);
        }
    }
    log_event("WIFI", "cannot persist or read share_token; using temporary key");
    return key;
}

bool ct_equal(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    }
    return diff == 0;
}

std::string url_decode(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
                if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
                return -1;
            };
            int hi = hex(s[i + 1]), lo = hex(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(s[i] == '+' ? ' ' : s[i]);
    }
    return out;
}

std::string html_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8u);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '<': out += "\\u003c"; break;
            case '>': out += "\\u003e"; break;
            case '/': out += "\\/"; break;
            default:
                if (c < 0x20u) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

// Parse RFC 7233 single byte range ("bytes=start-end", "bytes=start-", "bytes=-suffix").
// Returns: 0 = no Range / ignore multi-range (serve 200), 1 = valid single range (206), -1 = unsatisfiable (416).
int parse_byte_range(std::string_view range_hdr, uint64_t file_size, uint64_t &start, uint64_t &end) noexcept {
    if (range_hdr.empty()) return 0;
    if (range_hdr.size() < 7) return 0;
    // Case-insensitive "bytes=" prefix
    static constexpr char kPfx[] = "bytes=";
    for (size_t i = 0; i < 6; ++i) {
        if (std::tolower(static_cast<unsigned char>(range_hdr[i])) != kPfx[i]) return 0;
    }
    std::string_view spec = range_hdr.substr(6);
    if (spec.find(',') != std::string_view::npos) return 0;  // multi-range -> fall back to 200 OK
    size_t dash = spec.find('-');
    if (dash == std::string_view::npos) return 0;
    if (file_size == 0) return -1;

    std::string_view a = spec.substr(0, dash);
    std::string_view b = spec.substr(dash + 1);
    auto parse_u64 = [](std::string_view sv, uint64_t &out) noexcept -> bool {
        if (sv.empty()) return false;
        uint64_t v = 0;
        for (char c : sv) {
            if (c < '0' || c > '9') return false;
            uint64_t d = static_cast<uint64_t>(c - '0');
            if (v > (UINT64_MAX - d) / 10u) return false;
            v = v * 10u + d;
        }
        out = v;
        return true;
    };

    if (a.empty()) {
        // Suffix range: bytes=-N
        uint64_t suffix = 0;
        if (!parse_u64(b, suffix) || suffix == 0) return -1;
        start = (suffix >= file_size) ? 0u : (file_size - suffix);
        end = file_size - 1u;
        return 1;
    }

    uint64_t s = 0;
    if (!parse_u64(a, s)) return 0;
    if (s >= file_size) return -1;
    if (b.empty()) {
        start = s;
        end = file_size - 1u;
        return 1;
    }
    uint64_t e = 0;
    if (!parse_u64(b, e)) return 0;
    if (e < s) return -1;
    start = s;
    end = std::min(e, file_size - 1u);
    return 1;
}

std::string content_type_for(const std::filesystem::path &p) {
    std::string ext = p.extension().string();
    for (char &c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
    if (ext == ".png") return "image/png";
    if (ext == ".gif") return "image/gif";
    if (ext == ".mp4") return "video/mp4";
    return "application/octet-stream";
}

bool send_all(int fd, const void *data, size_t len, int flags = 0,
              const std::atomic<bool> *alive = nullptr) noexcept {
    using namespace std::chrono;
    const auto deadline = steady_clock::now() + milliseconds(1500);
    const auto *p = static_cast<const uint8_t *>(data);
    size_t sent = 0;
    while (sent < len) {
        if (alive && (!alive->load() || steady_clock::now() >= deadline)) return false;
        ssize_t n = ::send(fd, p + sent, len - sent,
                           MSG_NOSIGNAL | flags | (alive ? MSG_DONTWAIT : 0));
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && alive) {
            pollfd out{fd, POLLOUT | POLLRDHUP, 0};
            const int r = ::poll(&out, 1, 100);
            if (r < 0 && errno != EINTR) return false;
            if (r > 0 && (out.revents & (POLLERR | POLLHUP | POLLRDHUP | POLLNVAL))) return false;
            continue;
        }
        return false;
    }
    return true;
}

void send_simple_response(int fd, const char *status, const char *ctype,
                          const std::string &body, const std::string &extra_headers = "") {
    std::ostringstream hdr;
    hdr << "HTTP/1.1 " << status << "\r\n"
        << "Content-Type: " << ctype << "\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Cache-Control: no-store\r\n"
        << "Connection: close\r\n"
        << extra_headers
        << "\r\n";
    std::string hs = hdr.str();
    if (send_all(fd, hs.data(), hs.size()) && !body.empty()) {
        send_all(fd, body.data(), body.size());
    }
}

std::string extract_query_param(std::string_view query, std::string_view name) {
    size_t pos = 0;
    while (pos < query.size()) {
        size_t amp = query.find('&', pos);
        if (amp == std::string_view::npos) amp = query.size();
        std::string_view kv = query.substr(pos, amp - pos);
        size_t eq = kv.find('=');
        if (eq != std::string_view::npos && kv.substr(0, eq) == name) {
            return url_decode(kv.substr(eq + 1));
        }
        pos = amp + 1;
    }
    return {};
}

std::string extract_cookie(std::string_view headers, std::string_view name) {
    size_t pos = 0;
    while (pos < headers.size()) {
        size_t eol = headers.find("\r\n", pos);
        if (eol == std::string_view::npos) eol = headers.size();
        std::string_view line = headers.substr(pos, eol - pos);
        if (line.size() > 7) {
            std::string pfx(line.substr(0, 7));
            for (char &c : pfx) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (pfx == "cookie:") {
                std::string_view val = line.substr(7);
                size_t cur = 0;
                while (cur < val.size()) {
                    while (cur < val.size() && (val[cur] == ' ' || val[cur] == ';')) ++cur;
                    size_t semi = val.find(';', cur);
                    if (semi == std::string_view::npos) semi = val.size();
                    std::string_view pair = val.substr(cur, semi - cur);
                    size_t eq = pair.find('=');
                    if (eq != std::string_view::npos && pair.substr(0, eq) == name) {
                        return std::string(pair.substr(eq + 1));
                    }
                    cur = semi + 1;
                }
            }
        }
        pos = eol + 2;
    }
    return {};
}

std::string extract_header(std::string_view headers, std::string_view lower_name) {
    size_t pos = 0;
    while (pos < headers.size()) {
        size_t eol = headers.find("\r\n", pos);
        if (eol == std::string_view::npos) eol = headers.size();
        std::string_view line = headers.substr(pos, eol - pos);
        size_t colon = line.find(':');
        if (colon != std::string_view::npos && colon == lower_name.size()) {
            bool match = true;
            for (size_t i = 0; i < colon; ++i) {
                if (std::tolower(static_cast<unsigned char>(line[i])) != lower_name[i]) {
                    match = false;
                    break;
                }
            }
            if (match) {
                std::string_view val = line.substr(colon + 1);
                while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.remove_prefix(1);
                while (!val.empty() && (val.back() == ' ' || val.back() == '\t')) val.remove_suffix(1);
                return std::string(val);
            }
        }
        pos = eol + 2;
    }
    return {};
}

// Sanitize uploaded .cube filename -> lowercase "<safe_stem>.cube" or "" if invalid.
std::string sanitize_cube_filename(std::string_view raw) {
    // Strip any path prefix (both '/' and '\')
    size_t slash = raw.find_last_of("/\\");
    if (slash != std::string_view::npos) raw = raw.substr(slash + 1);
    if (raw.size() < 6 || raw.size() > 96) return {};
    std::string ext(raw.substr(raw.size() - 5));
    for (char &c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (ext != ".cube") return {};

    std::string_view stem_in = raw.substr(0, raw.size() - 5);
    std::string stem;
    stem.reserve(stem_in.size());
    for (unsigned char ch : stem_in) {
        if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-') {
            stem.push_back(static_cast<char>(ch));
        } else if (ch >= 'A' && ch <= 'Z') {
            stem.push_back(static_cast<char>(ch - 'A' + 'a'));
        } else if (ch == ' ' || ch == '.') {
            if (!stem.empty() && stem.back() != '_') stem.push_back('_');
        }
    }
    while (!stem.empty() && (stem.front() == '_' || stem.front() == '-')) stem.erase(stem.begin());
    while (!stem.empty() && (stem.back() == '_' || stem.back() == '-')) stem.pop_back();
    if (stem.empty() || stem.size() > 48) return {};
    return stem + ".cube";
}

bool save_bytes_atomic_0644(const std::filesystem::path &dst, const std::string &data, std::string &err) {
    std::error_code ec;
    std::filesystem::create_directories(dst.parent_path(), ec);
    if (ec) {
        err = "mkdir failed: " + ec.message();
        return false;
    }
    std::string tmpl = (dst.parent_path() / (".lut_tmp_XXXXXX")).string();
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    int fd = ::mkstemp(buf.data());
    if (fd < 0) {
        err = std::string("mkstemp failed: ") + std::strerror(errno);
        return false;
    }
    std::filesystem::path tmp_path(buf.data());
    size_t off = 0;
    while (off < data.size()) {
        ssize_t n = ::write(fd, data.data() + off, data.size() - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            err = std::string("write failed: ") + std::strerror(errno);
            ::close(fd);
            std::filesystem::remove(tmp_path, ec);
            return false;
        }
        off += static_cast<size_t>(n);
    }
    (void)::fchmod(fd, 0644);
    (void)::fsync(fd);
    ::close(fd);
    std::filesystem::rename(tmp_path, dst, ec);
    if (ec) {
        err = "rename failed: " + ec.message();
        std::filesystem::remove(tmp_path, ec);
        return false;
    }
    return true;
}

}  // namespace

std::string detect_lan_ip() {
    // The dedicated camera AP deliberately has no default route. Prefer
    // wlan0 even when Ethernet or a VPN supplies the route to the internet.
    ifaddrs *addresses = nullptr;
    if (::getifaddrs(&addresses) == 0) {
        char wifi[INET_ADDRSTRLEN]{};
        for (auto *a = addresses; a; a = a->ifa_next) {
            if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET || strcmp(a->ifa_name, "wlan0")) continue;
            const auto *addr = reinterpret_cast<const sockaddr_in *>(a->ifa_addr);
            if (::inet_ntop(AF_INET, &addr->sin_addr, wifi, sizeof(wifi))) break;
        }
        ::freeifaddrs(addresses);
        if (*wifi) return wifi;
    }
    int s = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0) return "127.0.0.1";
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(1);
    ::inet_pton(AF_INET, "10.255.255.255", &dst.sin_addr);
    std::string ip = "127.0.0.1";
    if (::connect(s, reinterpret_cast<sockaddr *>(&dst), sizeof(dst)) == 0) {
        sockaddr_in local{};
        socklen_t len = sizeof(local);
        if (::getsockname(s, reinterpret_cast<sockaddr *>(&local), &len) == 0) {
            char buf[INET_ADDRSTRLEN]{};
            if (::inet_ntop(AF_INET, &local.sin_addr, buf, sizeof(buf))) {
                ip = buf;
            }
        }
    }
    ::close(s);
    return ip;
}

WifiShareServer::WifiShareServer(const std::filesystem::path &media_root,
                                 uint16_t port,
                                 std::filesystem::path user_luts_dir)
    : root_(media_root),
      user_luts_dir_(user_luts_dir.empty() ? (default_config_path().parent_path() / "luts")
                                           : std::move(user_luts_dir)),
      requested_port_(port) {}

WifiShareServer::~WifiShareServer() {
    stop();
}

bool WifiShareServer::token_valid(const std::string &candidate) const noexcept {
    return !token_.empty() && ct_equal(candidate, token_);
}

// -------- Minimal mDNS responder so StickS3 viewfinders can auto-discover FilmBox --------
namespace mdns_detail {
void put_name(std::vector<uint8_t> &out, const char *name) {
    const char *p = name;
    while (*p) {
        const char *dot = std::strchr(p, '.');
        const size_t len = dot ? static_cast<size_t>(dot - p) : std::strlen(p);
        if (len == 0 || len > 63) break;
        out.push_back(static_cast<uint8_t>(len));
        out.insert(out.end(), p, p + len);
        if (!dot) break;
        p = dot + 1;
    }
    out.push_back(0);
}
void put16(std::vector<uint8_t> &v, uint16_t x) {
    v.push_back(static_cast<uint8_t>(x >> 8));
    v.push_back(static_cast<uint8_t>(x));
}
void put32(std::vector<uint8_t> &v, uint32_t x) {
    put16(v, static_cast<uint16_t>(x >> 16));
    put16(v, static_cast<uint16_t>(x));
}
void put_txt(std::vector<uint8_t> &v, const std::string &s) {
    if (s.size() > 255) return;
    v.push_back(static_cast<uint8_t>(s.size()));
    v.insert(v.end(), s.begin(), s.end());
}
std::string read_name(const uint8_t *p, size_t len, size_t off, size_t &next) {
    std::string name;
    size_t cur = off;
    bool jumped = false;
    next = 0;
    for (int guard = 0; guard < 128 && cur < len; ++guard) {
        const uint8_t l = p[cur];
        if (l == 0) {
            ++cur;
            if (!jumped) next = cur;
            break;
        }
        if ((l & 0xC0) == 0xC0) {
            if (cur + 1 >= len) break;
            if (!jumped) { next = cur + 2; jumped = true; }
            cur = ((static_cast<size_t>(l & 0x3F)) << 8) | p[cur + 1];
            continue;
        }
        if (cur + 1 + l > len) break;
        if (!name.empty()) name.push_back('.');
        for (size_t i = 0; i < l; ++i)
            name.push_back(static_cast<char>(std::tolower(p[cur + 1 + i])));
        cur += 1 + l;
        if (!jumped) next = cur;
    }
    return name;
}
uint32_t now_ms() {
    return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
}  // namespace mdns_detail

void WifiShareServer::start_mdns() {
    using namespace mdns_detail;
    if (mdns_running_.load()) return;
    const size_t colon = host_port_.rfind(':');
    mdns_ip_ = (colon == std::string::npos) ? host_port_ : host_port_.substr(0, colon);
    in_addr lan{};
    if (mdns_ip_ == "127.0.0.1" || inet_pton(AF_INET, mdns_ip_.c_str(), &lan) != 1) {
        log_event("MDNS", "no IPv4; discovery disabled");
        return;
    }
    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        log_event("MDNS", "socket failed; discovery disabled");
        return;
    }
    int yes = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
#ifdef SO_REUSEPORT
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &yes, sizeof(yes));
#endif
    sockaddr_in bind_addr{};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_port = htons(5353);
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (::bind(fd, reinterpret_cast<sockaddr *>(&bind_addr), sizeof(bind_addr)) < 0) {
        log_event("MDNS", "bind 5353 failed; discovery disabled");
        ::close(fd);
        return;
    }
    ::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &lan, sizeof(lan));
    const unsigned char ttl = 255;
    ::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
    ip_mreq mreq{};
    mreq.imr_multiaddr.s_addr = inet_addr("224.0.0.251");
    mreq.imr_interface = lan;
    if (::setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0) {
        log_event("MDNS", "multicast join failed; discovery disabled");
        ::close(fd);
        return;
    }
    mdns_fd_ = fd;
    mdns_running_.store(true);
    mdns_thread_ = std::thread(&WifiShareServer::mdns_loop, this);
    log_event("MDNS", "advertising _filmbox._tcp on " + mdns_ip_ + ":" + std::to_string(bound_port_));
}

void WifiShareServer::stop_mdns() noexcept {
    mdns_running_.store(false);
    if (mdns_thread_.joinable()) mdns_thread_.join();
    if (mdns_fd_ >= 0) {
        ::close(mdns_fd_);
        mdns_fd_ = -1;
    }
}

void WifiShareServer::mdns_loop() {
    using namespace mdns_detail;
    sockaddr_in mcast{};
    mcast.sin_family = AF_INET;
    mcast.sin_port = htons(5353);
    mcast.sin_addr.s_addr = inet_addr("224.0.0.251");

    auto build_response = [&]() {
        std::vector<uint8_t> r(12, 0);
        const bool live_now = live_.load();
        // PTR _filmbox._tcp.local -> filmbox._filmbox._tcp.local
        put_name(r, "_filmbox._tcp.local");
        put16(r, 12); put16(r, 1); put32(r, 5);
        std::vector<uint8_t> rd;
        put_name(rd, "filmbox._filmbox._tcp.local");
        put16(r, static_cast<uint16_t>(rd.size()));
        r.insert(r.end(), rd.begin(), rd.end());
        // SRV filmbox._filmbox._tcp.local -> filmbox.local:<port>
        put_name(r, "filmbox._filmbox._tcp.local");
        put16(r, 33); put16(r, 1); put32(r, 5);
        rd.clear();
        put16(rd, 0); put16(rd, 0); put16(rd, bound_port_); put_name(rd, "filmbox.local");
        put16(r, static_cast<uint16_t>(rd.size()));
        r.insert(r.end(), rd.begin(), rd.end());
        // TXT: pairing data is only exposed while LIVE view is active.
        put_name(r, "filmbox._filmbox._tcp.local");
        put16(r, 16); put16(r, 1); put32(r, 5);
        rd.clear();
        put_txt(rd, "path=/live.mjpg");
        put_txt(rd, "fit=135x240");
        put_txt(rd, live_now ? "live=1" : "live=0");
        // Never advertise the persistent gallery credential.
        put_txt(rd, "vf=2");
        if (live_now) put_txt(rd, "key=" + live_token_);
        put16(r, static_cast<uint16_t>(rd.size()));
        r.insert(r.end(), rd.begin(), rd.end());
        // A filmbox.local -> LAN IPv4
        put_name(r, "filmbox.local");
        put16(r, 1); put16(r, 1); put32(r, 5);
        in_addr ip{};
        inet_pton(AF_INET, mdns_ip_.c_str(), &ip);
        put16(r, 4);
        const auto *b = reinterpret_cast<const uint8_t *>(&ip.s_addr);
        r.insert(r.end(), b, b + 4);
        r[2] = 0x84; r[3] = 0x00;  // QR=1, AA=1
        r[4] = 0; r[5] = 0;        // QDCOUNT
        r[6] = 0; r[7] = 4;        // ANCOUNT
        r[8] = 0; r[9] = 0; r[10] = 0; r[11] = 0;
        return r;
    };
    auto send_announce = [&]() {
        const auto r = build_response();
        ::sendto(mdns_fd_, r.data(), r.size(), 0, reinterpret_cast<const sockaddr *>(&mcast), sizeof(mcast));
    };

    uint32_t last_announce = now_ms();
    bool last_live = live_.load();
    send_announce();
    uint8_t buf[1500];
    while (mdns_running_.load()) {
        pollfd pfd{mdns_fd_, POLLIN, 0};
        const int pr = ::poll(&pfd, 1, 250);
        const uint32_t now = now_ms();
        const bool live_now = live_.load();
        if (live_now != last_live) {
            last_live = live_now;
            send_announce();
            last_announce = now;
        }
        if (now - last_announce >= 5000) {
            send_announce();
            last_announce = now;
        }
        if (pr <= 0 || !(pfd.revents & POLLIN)) continue;
        sockaddr_in from{};
        socklen_t fromlen = sizeof(from);
        const ssize_t n = ::recvfrom(mdns_fd_, buf, sizeof(buf), 0,
                                     reinterpret_cast<sockaddr *>(&from), &fromlen);
        if (n < 12) continue;
        const uint16_t flags = static_cast<uint16_t>((buf[2] << 8) | buf[3]);
        if (flags & 0x8000) continue;  // ignore responses
        const uint16_t qd = static_cast<uint16_t>((buf[4] << 8) | buf[5]);
        if (qd == 0) continue;
        size_t off = 12;
        bool match = false;
        for (uint16_t q = 0; q < qd && off + 4 <= static_cast<size_t>(n); ++q) {
            size_t next = 0;
            const std::string name = read_name(buf, static_cast<size_t>(n), off, next);
            if (!next || next + 4 > static_cast<size_t>(n)) break;
            const uint16_t qtype = static_cast<uint16_t>((buf[next] << 8) | buf[next + 1]);
            off = next + 4;
            if (name == "_filmbox._tcp.local" || name == "filmbox._filmbox._tcp.local" ||
                name == "filmbox.local") {
                if (qtype == 12 || qtype == 33 || qtype == 16 || qtype == 1 || qtype == 255) match = true;
            }
        }
        if (!match) continue;
        auto rsp = build_response();
        rsp[0] = buf[0]; rsp[1] = buf[1];
        ::sendto(mdns_fd_, rsp.data(), rsp.size(), 0, reinterpret_cast<const sockaddr *>(&mcast), sizeof(mcast));
        if (from.sin_port != 0 && from.sin_port != htons(5353)) {
            ::sendto(mdns_fd_, rsp.data(), rsp.size(), 0, reinterpret_cast<const sockaddr *>(&from), sizeof(from));
        }
    }
}

bool WifiShareServer::start(std::string *err_out) {
    if (running_.load()) return true;
    error_.clear();

    std::error_code ec;
    std::filesystem::create_directories(root_, ec);
    canonical_root_ = std::filesystem::weakly_canonical(root_, ec);
    if (ec || canonical_root_.empty()) {
        canonical_root_ = std::filesystem::absolute(root_);
    }

    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        error_ = "socket failed";
        if (err_out) *err_out = error_;
        return false;
    }
    int opt = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(requested_port_);
    if (::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
        error_ = std::string("bind port ") + std::to_string(requested_port_) + " failed: " + std::strerror(errno);
        ::close(fd);
        if (err_out) *err_out = error_;
        return false;
    }
    if (::listen(fd, 16) < 0) {
        error_ = std::string("listen failed: ") + std::strerror(errno);
        ::close(fd);
        if (err_out) *err_out = error_;
        return false;
    }

    sockaddr_in actual{};
    socklen_t alen = sizeof(actual);
    bound_port_ = requested_port_;
    if (::getsockname(fd, reinterpret_cast<sockaddr *>(&actual), &alen) == 0) {
        bound_port_ = ntohs(actual.sin_port);
    }

    if (token_.empty()) token_ = share_token();
    live_token_ = generate_token(24);
    std::string ip = detect_lan_ip();
    host_port_ = ip + ":" + std::to_string(bound_port_);
    url_ = "http://" + host_port_ + "/?key=" + token_;
    qr_ = encode_qr_text(url_);

    listen_fd_ = fd;
    running_.store(true);
    thread_ = std::thread(&WifiShareServer::serve_loop, this);
    log_event("WIFI", "started " + host_port_ + " root=" + canonical_root_.string());
    start_mdns();
    return true;
}

void WifiShareServer::stop() noexcept {
    if (!running_.exchange(false)) return;
    allow_direct_ = false;
    {
        std::lock_guard lock(mu_);
        wipe_pair_secrets_locked();
        pair_phase_ = PairPhase::Idle;
    }
    close_direct_socket();
    stop_mdns();
    {
        std::lock_guard lock(mu_);
        if (request_fd_ >= 0) ::shutdown(request_fd_, SHUT_RDWR);
        for (auto &c : clients_) if (c.fd >= 0) ::shutdown(c.fd, SHUT_RDWR);
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    for (auto &c : clients_) if (c.thread.joinable()) c.thread.join();
    if (live_.exchange(false)) log_event("LIVE", "stopped");
    shutter_.finish();
    live_token_.clear();
    osd_ = {};
    next_battery_check_ = {};
    latest_.reset();
    if (listen_fd_ >= 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    log_event("WIFI", "stopped");
}

void WifiShareServer::serve_loop() {
    while (running_.load()) {
        pollfd pfd{listen_fd_, POLLIN, 0};
        int rc = ::poll(&pfd, 1, 100);
        if (rc <= 0) continue;
        if (!(pfd.revents & POLLIN)) continue;

        sockaddr_in peer{};
        socklen_t plen = sizeof(peer);
        int cfd = ::accept4(listen_fd_, reinterpret_cast<sockaddr *>(&peer), &plen, SOCK_CLOEXEC);
        if (cfd < 0) continue;

        timeval tv{5, 0};
        ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        ::setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        {
            std::lock_guard lock(mu_);
            if (!running_) { ::close(cfd); break; }
            request_fd_ = cfd;
        }
        try { handle_client(cfd); }
        catch (const std::exception &) { log_event("WIFI", "request failed"); }
        std::lock_guard lock(mu_);
        request_fd_ = -1;
        ::close(cfd);
    }
}

// UI thread only. The HTTP listener binds INADDR_ANY, so only multicast
// membership and the displayed address need refreshing after Wi-Fi/DHCP changes.
void WifiShareServer::refresh_network() {
    const auto now = std::chrono::steady_clock::now();
    if (live_ && now >= next_battery_check_) {
        next_battery_check_ = now + std::chrono::seconds(30);
        int pct = -1;
        std::ifstream capacity("/sys/class/power_supply/bq27220-0/capacity");
        if (!(capacity >> pct)) pct = -1;
        std::lock_guard lock(mu_);
        osd_.battery(pct);
    }
    const auto ip = detect_lan_ip();
    update_direct();
    const auto address = ip + ":" + std::to_string(bound_port_);
    if (address == host_port_ && (mdns_running_ || ip == "127.0.0.1")) return;
    stop_mdns();
    host_port_ = address;
    url_ = "http://" + host_port_ + "/?key=" + token_;
    qr_ = encode_qr_text(url_);
    start_mdns();
}

void WifiShareServer::wipe_pair_secrets_locked() noexcept {
    auto wipe_str = [](std::string &s) {
        for (volatile char &ch : s) ch = 0;
        s.clear();
    };
    wipe_str(pair_psk_);
    wipe_str(pair_ssid_);
    wipe_str(pair_sid_);
    pair_shared_.fill(0);
    pair_nonce_.fill(0);
    pair_sas_ = 0;
}

void WifiShareServer::close_direct_socket() noexcept {
    if (direct_fd_ >= 0) {
        ::close(direct_fd_);
        direct_fd_ = -1;
    }
    direct_lease_ = DirectLease::None;
    direct_rx_.clear();
}

bool WifiShareServer::open_direct_lease(DirectLease want) {
    if (want == DirectLease::None) {
        close_direct_socket();
        return true;
    }
    const char *no_direct = std::getenv("FILMBOX_NO_DIRECT");
    if (no_direct && no_direct[0] == '1') {
        return false;
    }
    const char *cmd = (want == DirectLease::Pair) ? "pair\n" : "direct\n";
    // Seamless in-place upgrade from Pairing AP -> Direct LIVE AP on the same lease socket.
    if (direct_fd_ >= 0) {
        if (direct_lease_ == want) return true;
        if (direct_lease_ == DirectLease::Pair && want == DirectLease::Direct) {
            if (send_all(direct_fd_, cmd, std::strlen(cmd))) {
                direct_lease_ = DirectLease::Direct;
                log_event("DIRECT", "upgraded lease pair -> direct");
                return true;
            }
        }
        close_direct_socket();
    }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strcpy(addr.sun_path, "/run/filmbox-direct.sock");
    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return false;
    if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return false;
    }
    if (!send_all(fd, cmd, std::strlen(cmd))) {
        ::close(fd);
        return false;
    }
    direct_fd_ = fd;
    direct_lease_ = want;
    direct_rx_.clear();
    return true;
}

void WifiShareServer::poll_direct_socket() {
    if (direct_fd_ < 0) return;
    char buf[256];
    for (;;) {
        const ssize_t n = ::read(direct_fd_, buf, sizeof(buf));
        if (n > 0) {
            direct_rx_.append(buf, static_cast<size_t>(n));
            size_t nl = 0;
            while ((nl = direct_rx_.find('\n')) != std::string::npos) {
                std::string line = direct_rx_.substr(0, nl);
                direct_rx_.erase(0, nl + 1);
                while (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.starts_with("PAIR ")) {
                    const size_t sp = line.find(' ', 5);
                    if (sp != std::string::npos) {
                        std::string ssid = line.substr(5, sp - 5);
                        std::string psk = line.substr(sp + 1);
                        if (ssid.starts_with("FilmBox-") && ssid.size() == 16 && psk.size() == 32) {
                            std::lock_guard lock(mu_);
                            if (pair_phase_ == PairPhase::StartingAp) {
                                pair_ssid_ = std::move(ssid);
                                pair_psk_ = std::move(psk);
                                pair_ap_ssid_ = std::string(fbpair::kPairApPrefix) + pair_ssid_.substr(12, 4);
                                pair_phase_ = PairPhase::WaitingPeer;
                                pair_deadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(60);
                                log_event("PAIR", "pairing AP ready ssid=" + pair_ap_ssid_);
                            }
                        }
                    }
                    for (volatile char &ch : line) ch = 0;
                } else if (line.starts_with("ERR ")) {
                    std::lock_guard lock(mu_);
                    if (pair_phase_ == PairPhase::StartingAp || pair_phase_ == PairPhase::WaitingPeer) {
                        pair_error_ = line.substr(4);
                        pair_phase_ = PairPhase::Failed;
                    }
                    log_event("DIRECT", "helper " + line);
                } else if (line == "OK") {
                    log_event("DIRECT", "dedicated camera AP active");
                }
            }
            continue;
        }
        if (n == 0) {
            close_direct_socket();
            std::lock_guard lock(mu_);
            if (pair_phase_ == PairPhase::StartingAp || pair_phase_ == PairPhase::WaitingPeer) {
                pair_error_ = "DIRECT AP CLOSED";
                pair_phase_ = PairPhase::Failed;
            }
            return;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) return;
        if (errno == EINTR) continue;
        close_direct_socket();
        return;
    }
}

void WifiShareServer::update_direct() {
    poll_direct_socket();
    if (direct_lease_ == DirectLease::Pair) return;
    if (!allow_direct_) {
        close_direct_socket();
        return;
    }
    if (direct_fd_ < 0) {
        (void)open_direct_lease(DirectLease::Direct);
    }
}

void WifiShareServer::enable_live(bool allow_direct) {
    {
        std::lock_guard lock(mu_);
        wipe_pair_secrets_locked();
        pair_phase_ = PairPhase::Idle;
    }
    live_ = true;
    allow_direct_ = allow_direct;
    if (allow_direct_) {
        (void)open_direct_lease(DirectLease::Direct);
        refresh_network();
    }
    log_event("LIVE", "started " + host_port_);
}

void WifiShareServer::start_pairing() {
    allow_direct_ = false;
    {
        std::lock_guard lock(mu_);
        wipe_pair_secrets_locked();
        pair_error_.clear();
        pair_ap_ssid_.clear();
        pair_phase_ = PairPhase::StartingAp;
        pair_deadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(65);
    }
    if (!open_direct_lease(DirectLease::Pair)) {
        std::lock_guard lock(mu_);
        pair_phase_ = PairPhase::Failed;
        pair_error_ = "DIRECT AP NOT INSTALLED";
        log_event("PAIR", "failed: filmbox-direct.socket unavailable");
        return;
    }
    log_event("PAIR", "starting pairing AP");
}

void WifiShareServer::cancel_pairing() {
    {
        std::lock_guard lock(mu_);
        wipe_pair_secrets_locked();
        pair_phase_ = PairPhase::Idle;
    }
    if (direct_lease_ == DirectLease::Pair) {
        close_direct_socket();
    }
    log_event("PAIR", "cancelled");
}

void WifiShareServer::confirm_pairing() {
    std::lock_guard lock(mu_);
    if (pair_phase_ == PairPhase::ConfirmCode) {
        pair_phase_ = PairPhase::Approved;
        pair_deadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        log_event("PAIR", "user confirmed SAS code");
    }
}

void WifiShareServer::poll_pairing() {
    poll_direct_socket();
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard lock(mu_);
    if ((pair_phase_ == PairPhase::StartingAp || pair_phase_ == PairPhase::WaitingPeer ||
         pair_phase_ == PairPhase::ConfirmCode || pair_phase_ == PairPhase::Approved) &&
        now >= pair_deadline_) {
        wipe_pair_secrets_locked();
        pair_error_ = (pair_phase_ == PairPhase::StartingAp) ? "DIRECT AP START TIMEOUT" : "PAIRING TIMED OUT";
        pair_phase_ = PairPhase::Failed;
        log_event("PAIR", "timed out");
    }
}

bool WifiShareServer::pair_ready_for_live() const {
    std::lock_guard lock(mu_);
    if (pair_phase_ != PairPhase::Done) return false;
    return std::chrono::steady_clock::now() - pair_done_at_ >= std::chrono::milliseconds(350);
}

PairSnapshot WifiShareServer::pair_snapshot() const {
    std::lock_guard lock(mu_);
    PairSnapshot snap;
    snap.phase = pair_phase_;
    snap.sas_code = pair_sas_;
    snap.pair_ap_ssid = pair_ap_ssid_;
    snap.error = pair_error_;
    const auto now = std::chrono::steady_clock::now();
    if (pair_deadline_ > now) {
        snap.seconds_left = static_cast<int>(
            std::chrono::duration_cast<std::chrono::seconds>(pair_deadline_ - now).count());
    }
    return snap;
}

void WifiShareServer::handle_pair_request(int client_fd,
                                          std::string_view method,
                                          std::string_view path_part,
                                          std::string_view query_part) {
    if (!is_pair_peer(client_fd)) {
        send_simple_response(client_fd, "403 Forbidden", "text/plain", "Pairing restricted to pairing AP\n");
        return;
    }

    if (path_part == "/pair/start") {
        if (method != "POST") {
            send_simple_response(client_fd, "405 Method Not Allowed", "text/plain", "POST required\n");
            return;
        }
        const std::string pub_hex = extract_query_param(query_part, "pub");
        uint8_t pub_s3[32]{};
        if (!fbpair::from_hex(pub_hex.data(), pub_hex.size(), pub_s3, 32) || fbpair::is_all_zero32(pub_s3)) {
            send_simple_response(client_fd, "400 Bad Request", "text/plain", "invalid pub\n");
            return;
        }

        uint8_t priv_cpz[32]{}, pub_cpz[32]{}, shared[32]{}, nonce[16]{}, sid_raw[8]{};
        fill_random_bytes(priv_cpz, sizeof(priv_cpz));
        fill_random_bytes(nonce, sizeof(nonce));
        fill_random_bytes(sid_raw, sizeof(sid_raw));
        fbpair::x25519_public(pub_cpz, priv_cpz);
        fbpair::x25519(shared, priv_cpz, pub_s3);
        std::memset(priv_cpz, 0, sizeof(priv_cpz));
        if (fbpair::is_all_zero32(shared)) {
            send_simple_response(client_fd, "400 Bad Request", "text/plain", "weak key\n");
            return;
        }

        char sid_hex[17]{}, pub_out_hex[65]{}, nonce_hex[33]{};
        fbpair::to_hex(sid_raw, 8, sid_hex);
        fbpair::to_hex(pub_cpz, 32, pub_out_hex);
        fbpair::to_hex(nonce, 16, nonce_hex);
        const uint32_t sas = fbpair::sas_code(shared, pub_s3, pub_cpz);

        {
            std::lock_guard lock(mu_);
            if (pair_phase_ != PairPhase::WaitingPeer && pair_phase_ != PairPhase::ConfirmCode) {
                std::memset(shared, 0, sizeof(shared));
                send_simple_response(client_fd, "503 Service Unavailable", "text/plain", "pairing not active\n");
                return;
            }
            pair_sid_ = sid_hex;
            std::memcpy(pair_shared_.data(), shared, 32);
            std::memcpy(pair_nonce_.data(), nonce, 16);
            pair_sas_ = sas;
            pair_phase_ = PairPhase::ConfirmCode;
            const auto min_dead = std::chrono::steady_clock::now() + std::chrono::seconds(45);
            if (pair_deadline_ < min_dead) pair_deadline_ = min_dead;
        }
        std::memset(shared, 0, sizeof(shared));

        char body[160];
        std::snprintf(body, sizeof(body), "id=%s&pub=%s&nonce=%s\n", sid_hex, pub_out_hex, nonce_hex);
        log_event("PAIR", "peer connected; awaiting ENTER confirm");
        send_simple_response(client_fd, "200 OK", "text/plain", body);
        return;
    }

    if (path_part == "/pair/poll") {
        if (method != "GET") {
            send_simple_response(client_fd, "405 Method Not Allowed", "text/plain", "GET required\n");
            return;
        }
        const std::string sid = extract_query_param(query_part, "id");
        std::string ct_hex;
        char mac_hex[65]{};
        int status_code = 410;
        {
            std::lock_guard lock(mu_);
            if (sid.empty() || !ct_equal(sid, pair_sid_)) {
                status_code = 410;
            } else if (pair_phase_ == PairPhase::ConfirmCode) {
                status_code = 202;
            } else if (pair_phase_ == PairPhase::Approved) {
                const std::string plain = pair_ssid_ + " " + pair_psk_;
                std::vector<uint8_t> ct(plain.size());
                uint8_t mac[32]{};
                fbpair::encrypt_payload(pair_shared_.data(), pair_nonce_.data(),
                                        reinterpret_cast<const uint8_t *>(plain.data()), plain.size(),
                                        ct.data(), mac);
                ct_hex.resize(ct.size() * 2 + 1);
                fbpair::to_hex(ct.data(), ct.size(), ct_hex.data());
                ct_hex.pop_back();
                fbpair::to_hex(mac, 32, mac_hex);
                wipe_pair_secrets_locked();
                pair_phase_ = PairPhase::Done;
                pair_done_at_ = std::chrono::steady_clock::now();
                status_code = 200;
            }
        }
        if (status_code == 202) {
            send_simple_response(client_fd, "202 Accepted", "text/plain", "status=waiting\n");
        } else if (status_code == 200) {
            log_event("PAIR", "delivered encrypted direct credentials; completing");
            send_simple_response(client_fd, "200 OK", "text/plain",
                                 "ct=" + ct_hex + "&mac=" + std::string(mac_hex) + "\n");
        } else {
            send_simple_response(client_fd, "410 Gone", "text/plain", "pairing session gone\n");
        }
        return;
    }

    send_simple_response(client_fd, "404 Not Found", "text/plain", "Not Found\n");
}

void WifiShareServer::show_notice(std::string_view text) {
    std::lock_guard lock(mu_);
    osd_.show(text, std::chrono::steady_clock::now());
}

void WifiShareServer::publish(const uint8_t *pixels, uint32_t w, uint32_t h, bool bgr) {
    if (!viewers_ || !pixels || !w || !h) return;
    // Immutable snapshot: JPEG compression and slow sockets never hold the UI lock.
    auto frame = std::make_shared<Frame>();
    frame->w = w;
    frame->h = h;
    frame->bgr = bgr;
    frame->bytes.assign(pixels, pixels + static_cast<size_t>(w) * h * 3);
    {
        std::lock_guard lock(mu_);
        if (!viewers_) return;
        latest_ = std::move(frame);
    }
    cv_.notify_all();
}

void WifiShareServer::dispatch_live(int fd, bool stream, int fps, int quality, int rotate, const std::string &cookie) {
    std::unique_lock lock(mu_);
    if (running_ && live_) {
        for (size_t i = stream ? 0 : 2; i < (stream ? 2u : 3u); ++i) {
            auto &c = clients_[i];
            if (c.fd >= 0) continue;
            if (c.thread.joinable()) c.thread.join(); // fd cleared as worker's last locked action
            c.fd = ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
            if (c.fd < 0) break;
            ++viewers_;
            try {
                c.thread = std::thread([this, &c, stream, fps, quality, rotate, cookie] {
                    try {
                        log_event("LIVE", "connected viewers=" + std::to_string(viewers()));
                        send_live(c.fd, stream, fps, quality, rotate, cookie);
                    } catch (const std::exception &) {
                        log_event("LIVE", "stream failed");
                    }
                    std::lock_guard guard(mu_);
                    ::close(c.fd);
                    c.fd = -1;
                    if (--viewers_ == 0) latest_.reset();
                    log_event("LIVE", "disconnected viewers=" + std::to_string(viewers()));
                });
                return;
            } catch (...) {
                --viewers_;
                ::close(c.fd);
                c.fd = -1;
                break;
            }
        }
    }
    lock.unlock();
    send_simple_response(fd, "503 Service Unavailable", "text/plain", "LIVE unavailable or busy\n");
}

// Fit the entire sensor view onto a portrait StickS3. Bilinear sampling before
// JPEG compression reduces high-frequency noise and the required TCP window.
static void fit_portrait(std::vector<uint8_t> &dst, const uint8_t *src, int w, int h, int rot) {
    const double scale = std::min(135.0 / h, 240.0 / w);
    const int dw = std::lround(h * scale), dh = std::lround(w * scale);
    dst.assign(135 * 240 * 3, 0);
    // A portrait column always samples the same two source rows.
    struct RowSample { int offset, weight; };
    std::array<RowSample, 135> rows;
    for (int x = 0; x < dw; ++x) {
        const int sy = ((rot == 90 ? dw - 1 - x : x) * 2 + 1) * h * 128 / dw - 128;
        int iy = std::max(0, sy) >> 8, ay = std::max(0, sy) & 255;
        if (iy >= h - 1) { iy = h - 2; ay = 255; }
        rows[x] = {iy * w * 3, ay};
    }
    for (int y = 0; y < dh; ++y) {
        const int sx = ((rot == 90 ? y : dh - 1 - y) * 2 + 1) * w * 128 / dh - 128;
        int ix = std::max(0, sx) >> 8, ax = std::max(0, sx) & 255;
        if (ix >= w - 1) { ix = w - 2; ax = 255; }
        for (int x = 0; x < dw; ++x) {
            const auto [offset, ay] = rows[x];
            const auto *p = src + offset + ix * 3;
            auto *out = dst.data() + ((y + (240 - dh) / 2) * 135 + x + (135 - dw) / 2) * 3;
            for (int i = 0; i < 3; ++i) {
                const int top = p[i] * (256 - ax) + p[i + 3] * ax;
                const int bot = p[w * 3 + i] * (256 - ax) + p[w * 3 + i + 3] * ax;
                out[i] = static_cast<uint8_t>((top * (256 - ay) + bot * ay + 32768) >> 16);
            }
        }
    }
}

void WifiShareServer::send_live(int fd, bool stream, int fps, int quality, int rotate, const std::string &cookie) {
    using namespace std::chrono;
    const auto interval = microseconds(1000000 / fps);
    auto next = steady_clock::now();
    auto report = next;
    double enc_ms = 0;
    int sent = 0, encoded = 0;
    steady_clock::time_point last_send{};
    milliseconds max_gap{};
    uint32_t last_src_w = 0, last_src_h = 0;
    std::shared_ptr<const Frame> previous;
    std::vector<uint8_t> jpeg, portrait;
    int on = 1, buf = 8192;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf, sizeof(buf));
    while (running_) {
        std::unique_lock lock(mu_);
        if (!previous) {
            if (!cv_.wait_for(lock, seconds(5), [&] { return !running_ || latest_; })) {
                lock.unlock();
                log_event("LIVE", "no frame within 5s");
                send_simple_response(fd, "503 Service Unavailable", "text/plain", "No preview\n");
                return;
            }
            report = next = steady_clock::now();
        } else {
            cv_.wait_until(lock, next, [&] { return !running_.load(); });
            // Allow a slightly late preview to replace a duplicate. Never
            // delay the cached heartbeat while the camera is saving.
            if (running_ && latest_ == previous && !shutter_.busy()) {
                cv_.wait_until(lock, next + milliseconds(12), [&] {
                    return !running_ || latest_ != previous || shutter_.busy();
                });
            }
        }
        if (!running_) return;
        auto frame = latest_;
        const auto sampled = steady_clock::now();
        const auto osd = stream ? osd_.headers(sampled) : std::string{};
        lock.unlock();
        pollfd peer{fd, POLLRDHUP, 0};
        if (::poll(&peer, 1, 0) > 0 && peer.revents) return;
        if (!previous && stream) {
            log_event("LIVE", "started streaming");
            std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: multipart/x-mixed-replace; boundary=frame\r\n"
                              "Cache-Control: no-store\r\nConnection: close\r\n" + cookie + "\r\n";
            if (!send_all(fd, hdr.data(), hdr.size(), 0, &running_)) {
                log_event("LIVE", "send header failed");
                return;
            }
        }
        // Capture can stop the camera for several seconds. Keep sending the cached JPEG.
        if (previous != frame) {
            if (frame->w != last_src_w || frame->h != last_src_h) {
                last_src_w = frame->w;
                last_src_h = frame->h;
                log_event("LIVE", "source " + std::to_string(last_src_w) + "x" + std::to_string(last_src_h));
            }
            auto start = steady_clock::now();
            // Preview and quick review have different dimensions.
            const bool fit = rotate != 0 && frame->w >= 2 && frame->h >= 2;
            if (fit) fit_portrait(portrait, frame->bytes.data(), frame->w, frame->h, rotate);
            jpeg = encode_jpeg_memory(fit ? portrait.data() : frame->bytes.data(),
                                      fit ? 135 : frame->w, fit ? 240 : frame->h, 0,
                                      frame->bgr ? PixelOrder::BGR : PixelOrder::RGB, quality);
            enc_ms += duration<double, std::milli>(steady_clock::now() - start).count();
            ++encoded;
            previous = frame;
        }
        const std::string prefix = stream ? "--frame\r\n" :
            "HTTP/1.1 200 OK\r\nCache-Control: no-store\r\nConnection: close\r\n" + cookie;
        auto part = prefix + "Content-Type: image/jpeg\r\nContent-Length: " +
                    std::to_string(jpeg.size()) + "\r\nX-FilmBox-State: " +
                    (shutter_.busy() ? "saving" : "ready") + "\r\n" + osd + "\r\n";
        if (!send_all(fd, part.data(), part.size(), MSG_MORE, &running_) ||
            !send_all(fd, jpeg.data(), jpeg.size(), stream ? MSG_MORE : 0, &running_) ||
            !stream || !send_all(fd, "\r\n", 2, 0, &running_)) {
            log_event("LIVE", "send failed");
            return;
        }
        ++sent;
        const auto now = steady_clock::now();
        next = next_live_sample(next, sampled, now, interval);
        if (last_send != steady_clock::time_point{})
            max_gap = std::max(max_gap, duration_cast<milliseconds>(now - last_send));
        last_send = now;
        if (now - report >= seconds(5)) {
            log_event("LIVE", "fps=" + std::to_string(sent / duration<double>(now - report).count()) +
                      " enc_ms=" + std::to_string(enc_ms / std::max(1, encoded)) +
                      " max_gap_ms=" + std::to_string(max_gap.count()) +
                      " repeats=" + std::to_string(sent - encoded));
            report = now;
            sent = encoded = 0;
            max_gap = milliseconds::zero();
            enc_ms = 0;
        }
    }
}

void WifiShareServer::handle_client(int client_fd) {
    // Read HTTP headers completely (up to 16 KB) so POST bodies arriving in subsequent TCP segments work cleanly.
    std::string raw_req;
    raw_req.reserve(4096);
    size_t hdr_end = std::string::npos;
    char tmp[4096];
    while (hdr_end == std::string::npos && raw_req.size() < 16384) {
        ssize_t n = ::recv(client_fd, tmp, sizeof(tmp), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        raw_req.append(tmp, static_cast<size_t>(n));
        hdr_end = raw_req.find("\r\n\r\n");
    }
    if (hdr_end == std::string::npos) return;

    std::string_view hdr_block(raw_req.data(), hdr_end);
    size_t line_end = hdr_block.find("\r\n");
    if (line_end == std::string_view::npos) return;
    std::string_view req_line = hdr_block.substr(0, line_end);
    std::string_view headers = hdr_block.substr(line_end + 2);

    size_t sp1 = req_line.find(' ');
    if (sp1 == std::string_view::npos) return;
    size_t sp2 = req_line.find(' ', sp1 + 1);
    if (sp2 == std::string_view::npos) return;

    std::string_view method = req_line.substr(0, sp1);
    if (method != "GET" && method != "HEAD" && method != "POST") {
        send_simple_response(client_fd, "405 Method Not Allowed", "text/plain", "Method Not Allowed\n");
        return;
    }

    std::string_view target = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
    std::string_view path_part = target;
    std::string_view query_part;
    size_t qm = target.find('?');
    if (qm != std::string_view::npos) {
        path_part = target.substr(0, qm);
        query_part = target.substr(qm + 1);
    }

    if (path_part == "/pair/start" || path_part == "/pair/poll") {
        handle_pair_request(client_fd, method, path_part, query_part);
        return;
    }

    const std::string q_key = extract_query_param(query_part, "key");
    const std::string c_key = extract_cookie(headers, "fb_key");
    const bool live_route = path_part == "/live.jpg" || path_part == "/live.mjpg" || path_part == "/shoot";
    const bool session = live_route && live_.load() && !live_token_.empty() && ct_equal(q_key, live_token_);
    if (!session && !token_valid(q_key) && !token_valid(c_key)) {
        send_simple_response(client_fd, "403 Forbidden", "text/plain; charset=utf-8",
                             "403 Forbidden — scan the QR code on Cardputer Zero to access FilmBox Gallery.\n");
        return;
    }

    std::string set_cookie;
    if (token_valid(q_key)) {
        set_cookie = "Set-Cookie: fb_key=" + token_ + "; Path=/; HttpOnly; SameSite=Strict\r\n";
    }

    if (path_part == "/live.jpg" || path_part == "/live.mjpg") {
        if (method != "GET") {
            send_simple_response(client_fd, "405 Method Not Allowed", "text/plain", "GET required\n");
            return;
        }
        auto number = [&](const char *name, int fallback, int low, int high) {
            auto s = extract_query_param(query_part, name);
            int v = 0;
            auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
            return ec == std::errc{} && ptr == s.data() + s.size() ? std::clamp(v, low, high) : fallback;
        };
        int angle = number("rot", 90, 0, 270);
        if (extract_query_param(query_part, "fit") != "135x240" || (angle != 90 && angle != 270))
            angle = 0;
        dispatch_live(client_fd, path_part == "/live.mjpg", number("fps", 15, 1, 25),
                      number("q", 72, 30, 90), angle, set_cookie);
        return;
    }

    // Reserve the shutter before acknowledging, including between UI ticks.
    if (path_part == "/shoot") {
        if (method != "POST") {
            send_simple_response(client_fd, "405 Method Not Allowed", "text/plain", "POST required\n");
            return;
        }
        if (!live_.load()) {
            send_simple_response(client_fd, "503 Service Unavailable", "application/json",
                                 R"({"ok":false,"error":"live view not active"})");
            return;
        }
        if (!shutter_.request()) {
            send_simple_response(client_fd, "409 Conflict", "application/json",
                                 R"({"ok":false,"error":"camera busy"})");
            return;
        }
        log_event("LIVE", "shoot requested");
        send_simple_response(client_fd, "200 OK", "application/json", R"({"ok":true})");
        return;
    }

    // POST /upload-lut?name=xxx.cube — validate & atomically save custom 3D LUT to ~/.config/filmbox/luts/
    if (method == "POST" && path_part == "/upload-lut") {
        std::string safe_name = sanitize_cube_filename(extract_query_param(query_part, "name"));
        if (safe_name.empty()) {
            send_simple_response(client_fd, "400 Bad Request", "application/json",
                                 R"json({"ok":false,"error":"Invalid filename (must end with .cube)"})json");
            return;
        }
        std::string cl_str = extract_header(headers, "content-length");
        size_t content_len = 0;
        try {
            content_len = std::stoull(cl_str);
        } catch (...) {
            content_len = 0;
        }
        constexpr size_t kMaxLutBytes = 4u * 1024u * 1024u;
        if (content_len == 0 || content_len > kMaxLutBytes) {
            send_simple_response(client_fd, "413 Payload Too Large", "application/json",
                                 R"({"ok":false,"error":"LUT file must be 1 byte to 4 MB"})");
            return;
        }

        std::string body = raw_req.substr(hdr_end + 4);
        body.reserve(content_len);
        while (body.size() < content_len && running_.load()) {
            size_t want = std::min(sizeof(tmp), content_len - body.size());
            ssize_t n = ::recv(client_fd, tmp, want, 0);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            body.append(tmp, static_cast<size_t>(n));
        }
        if (body.size() != content_len) {
            send_simple_response(client_fd, "400 Bad Request", "application/json",
                                 R"({"ok":false,"error":"Incomplete upload"})");
            return;
        }

        // Write to temp file first & validate with real FilmBox .cube parser before publishing!
        std::error_code ec;
        std::filesystem::create_directories(user_luts_dir_, ec);
        std::filesystem::path check_tmp = user_luts_dir_ / (".validate_" + std::to_string(::getpid()) + ".cube");
        std::string save_err;
        if (!save_bytes_atomic_0644(check_tmp, body, save_err)) {
            send_simple_response(client_fd, "500 Internal Server Error", "application/json",
                                 std::string(R"({"ok":false,"error":")") + html_escape(save_err) + "\"}");
            return;
        }
        int lut_dim = 0;
        try {
            CubeLut parsed = load_cube_lut(check_tmp);
            lut_dim = parsed.size;
        } catch (const std::exception &e) {
            std::filesystem::remove(check_tmp, ec);
            send_simple_response(client_fd, "400 Bad Request", "application/json",
                                 std::string(R"({"ok":false,"error":"Invalid .cube LUT: )") +
                                     html_escape(e.what()) + "\"}");
            return;
        }

        std::filesystem::path final_lut = user_luts_dir_ / safe_name;
        std::filesystem::rename(check_tmp, final_lut, ec);
        if (ec) {
            std::filesystem::remove(check_tmp, ec);
            send_simple_response(client_fd, "500 Internal Server Error", "application/json",
                                 R"({"ok":false,"error":"Failed to save LUT"})");
            return;
        }
        luts_changed_.store(true);
        log_event("WIFI", "uploaded LUT " + final_lut.string() + " dim=" + std::to_string(lut_dim) +
                              " bytes=" + std::to_string(body.size()));
        std::ostringstream resp;
        resp << R"({"ok":true,"name":")" << safe_name << R"(","dim":)" << lut_dim
             << R"(,"bytes":)" << body.size() << "}";
        send_simple_response(client_fd, "200 OK", "application/json", resp.str());
        return;
    }

    // POST /delete-lut?name=xxx.cube — remove a user-installed .cube file inside user_luts_dir_
    if (method == "POST" && path_part == "/delete-lut") {
        std::string safe_name = sanitize_cube_filename(extract_query_param(query_part, "name"));
        if (safe_name.empty()) {
            send_simple_response(client_fd, "400 Bad Request", "application/json",
                                 R"({"ok":false,"error":"Invalid LUT name"})");
            return;
        }
        std::error_code ec;
        std::filesystem::path target_lut = user_luts_dir_ / safe_name;
        if (!std::filesystem::is_regular_file(target_lut, ec) || !std::filesystem::remove(target_lut, ec)) {
            send_simple_response(client_fd, "404 Not Found", "application/json",
                                 R"({"ok":false,"error":"LUT not found in user folder"})");
            return;
        }
        luts_changed_.store(true);
        log_event("WIFI", "deleted user LUT " + target_lut.string());
        send_simple_response(client_fd, "200 OK", "application/json", R"({"ok":true})");
        return;
    }

    if (method == "POST") {
        send_simple_response(client_fd, "404 Not Found", "text/plain", "Not Found\n");
        return;
    }

    // 0. JSON media manifest (/api/files) — enables iOS Shortcuts / batch sync into Photos
    if (path_part == "/api/files") {
        auto items = scan_media_library(canonical_root_);
        std::ostringstream js;
        js << "{\"count\":" << items.size() << ",\"files\":[";
        for (size_t i = 0; i < items.size(); ++i) {
            const auto &it = items[i];
            const char *kind = (it.kind == MediaKind::Photo) ? "photo" :
                               (it.kind == MediaKind::Timelapse) ? "timelapse" :
                               (it.kind == MediaKind::Gif) ? "gif" : "video";
            if (i > 0) js << ',';
            js << "{\"name\":\"" << json_escape(it.path.filename().string())
               << "\",\"rel\":\"" << json_escape(it.rel_path)
               << "\",\"kind\":\"" << kind
               << "\",\"bytes\":" << it.size_bytes
               << ",\"url\":\"/file/" << json_escape(it.rel_path) << "?key=" << json_escape(token_)
               << "\",\"dl\":\"/file/" << json_escape(it.rel_path) << "?dl=1&key=" << json_escape(token_)
               << "\"}";
        }
        js << "]}";
        send_simple_response(client_fd, "200 OK", "application/json; charset=utf-8",
                             (method == "HEAD") ? "" : js.str(), set_cookie);
        return;
    }

    // 1. Index page: mobile-first iPhone/Android Photos-friendly gallery + full-res lightbox + .cube LUT uploader
    if (path_part == "/" || path_part == "/index.html") {
        auto items = scan_media_library(canonical_root_);
        std::vector<std::string> user_luts;
        {
            std::error_code ec;
            if (std::filesystem::is_directory(user_luts_dir_, ec)) {
                for (std::filesystem::directory_iterator it(user_luts_dir_, ec), end; it != end && !ec; it.increment(ec)) {
                    if (!it->is_regular_file(ec)) continue;
                    std::string fn = it->path().filename().string();
                    if (fn.empty() || fn[0] == '.') continue;
                    std::string low = fn;
                    for (char &c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                    if (low.ends_with(".cube")) user_luts.push_back(fn);
                }
            }
            std::sort(user_luts.begin(), user_luts.end());
        }

        std::ostringstream items_js;
        items_js << "[";
        for (size_t i = 0; i < items.size(); ++i) {
            const auto &it = items[i];
            const char *kind = (it.kind == MediaKind::Photo) ? "photo" :
                               (it.kind == MediaKind::Timelapse) ? "timelapse" :
                               (it.kind == MediaKind::Gif) ? "gif" : "video";
            if (i > 0) items_js << ',';
            items_js << "{\"name\":\"" << json_escape(it.path.filename().string())
                     << "\",\"kind\":\"" << kind
                     << "\",\"kb\":" << (it.size_bytes / 1024u)
                     << ",\"url\":\"/file/" << json_escape(it.rel_path) << "?key=" << json_escape(token_)
                     << "\",\"dl\":\"/file/" << json_escape(it.rel_path) << "?dl=1&key=" << json_escape(token_)
                     << "\"}";
        }
        items_js << "]";

        std::ostringstream html;
        html << "<!doctype html><html><head><meta charset=utf-8>"
             << "<meta name=viewport content='width=device-width,initial-scale=1,viewport-fit=cover'>"
             << "<title>FilmBox Gallery & LUTs</title>"
             << "<style>"
             << "*{box-sizing:border-box}"
             << "body{margin:0;background:#0d1117;color:#e6eef2;font-family:-apple-system,BlinkMacSystemFont,system-ui,sans-serif;padding:12px 12px 28px}"
             << "h1{font-size:18px;margin:0 0 8px;color:#5ceec9;display:flex;align-items:baseline;justify-content:space-between}"
             << "h1 small{color:#8fa6b2;font-weight:400;font-size:13px}"
             << ".tip{background:#12202b;border:1px solid #264659;border-radius:8px;padding:8px 10px;margin-bottom:10px;font-size:12px;line-height:1.45;color:#bce6f2}"
             << ".tip b{color:#5ceec9}"
             << "details.box{background:#151d26;border:1px solid #2b3a4a;border-radius:8px;padding:8px 10px;margin-bottom:12px}"
             << "details.box summary{font-size:13px;font-weight:700;color:#fac35f;cursor:pointer;list-style:none;display:flex;justify-content:space-between;align-items:center}"
             << "details.box summary::-webkit-details-marker{display:none}"
             << ".row{display:flex;flex-wrap:wrap;gap:8px;align-items:center;margin-top:8px}"
             << ".msg{margin-top:6px;font-size:12px;color:#5ceec9}"
             << ".luts{display:flex;flex-wrap:wrap;gap:6px;margin-top:8px}"
             << ".chip{background:#1f2c3a;border:1px solid #35495e;border-radius:14px;padding:3px 9px;font-size:11px;display:inline-flex;align-items:center;gap:6px}"
             << ".chip button{background:none;border:none;color:#ff5e84;cursor:pointer;font-weight:700;padding:0}"
             << ".grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(156px,1fr));gap:10px}"
             << ".card{background:#161e28;border:1px solid #293848;border-radius:10px;overflow:hidden}"
             << ".thumb{position:relative;cursor:pointer;background:#0a0f14}"
             << ".thumb img{width:100%;aspect-ratio:4/3;object-fit:cover;display:block;-webkit-touch-callout:none;user-select:none;-webkit-user-drag:none}"
             << ".vid{width:100%;aspect-ratio:4/3;display:flex;flex-direction:column;align-items:center;justify-content:center;gap:4px;background:#13212f;color:#5ceec9;font-weight:700;font-size:13px;cursor:pointer}"
             << ".meta{padding:8px;font-size:12px}"
             << ".name{word-break:break-all;color:#d6e4ea;font-size:11px;line-height:1.3}"
             << ".sz{color:#7f96a3;font-size:11px;margin-top:2px}"
             << ".acts{display:flex;gap:6px;margin-top:7px}"
             << ".btn{display:inline-flex;align-items:center;justify-content:center;padding:6px 10px;background:#5ceec9;color:#08161a;text-decoration:none;border:none;border-radius:6px;font-weight:700;font-size:12px;cursor:pointer;flex:1}"
             << ".btn.ghost{background:#22303e;color:#d6e4ea;flex:0 0 auto;padding:6px 9px;font-weight:600}"
             << ".toast{position:fixed;left:50%;bottom:20px;transform:translateX(-50%);background:rgba(16,26,36,.96);border:1px solid #5ceec9;color:#e6eef2;padding:9px 14px;border-radius:20px;font-size:12px;z-index:200;max-width:90vw;text-align:center;display:none}"
             << ".lb{position:fixed;inset:0;background:rgba(7,10,14,.97);z-index:100;display:none;flex-direction:column;padding:env(safe-area-inset-top) 0 env(safe-area-inset-bottom)}"
             << ".lb.open{display:flex}"
             << ".lb-top{display:flex;align-items:center;justify-content:space-between;padding:10px 14px;border-bottom:1px solid #22303e;gap:8px}"
             << ".lb-title{font-size:12px;color:#d6e4ea;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}"
             << ".lb-close{background:#243240;color:#fff;border:none;border-radius:16px;padding:6px 12px;font-size:13px;font-weight:700;cursor:pointer;flex:0 0 auto}"
             << ".lb-stage{flex:1;min-height:0;display:flex;align-items:center;justify-content:center;position:relative;padding:8px;overflow:hidden}"
             << ".lb-stage img{max-width:100%;max-height:100%;object-fit:contain;border-radius:4px;-webkit-touch-callout:default!important;-webkit-user-select:auto!important;user-select:auto!important}"
             << ".lb-stage video{max-width:100%;max-height:100%;border-radius:4px;background:#000}"
             << ".lb-hint{text-align:center;padding:7px 12px;font-size:13px;font-weight:700;color:#5ceec9;background:#11222c;border-top:1px solid #213847}"
             << ".lb-hint small{display:block;font-weight:400;font-size:11px;color:#9ab2bf;margin-top:2px}"
             << ".lb-bar{display:flex;gap:6px;padding:10px;background:#101720;border-top:1px solid #22303e}"
             << ".lb-bar .btn{padding:9px 8px;font-size:12px;white-space:nowrap}"
             << "</style></head><body>"
             << "<h1>FilmBox Gallery <small>" << items.size() << " items</small></h1>"
             << "<div id=topTip class=tip>点击照片查看 <b>8MP 高清原图</b>，长按原图可直接「存储到“照片”」（完整保留 Ultra HDR）。</div>"
             << "<details class=box><summary><span>+ Upload 3D Film LUT (.cube)</span>"
             << "<small style='color:#8fa6b2;font-weight:400'>" << user_luts.size() << " custom</small></summary>"
             << "<div class=row><input id=lutFile type=file accept='.cube,.CUBE'>"
             << "<button class=btn style='flex:0 0 auto' onclick='uploadLut()'>Upload LUT</button></div>"
             << "<div id=lutMsg class=msg></div>";
        if (!user_luts.empty()) {
            html << "<div class=luts>";
            for (const auto &fn : user_luts) {
                std::string esc = html_escape(fn);
                html << "<span class=chip>" << esc
                     << "<button title='Delete' onclick=\"delLut('" << esc << "')\">&times;</button></span>";
            }
            html << "</div>";
        }
        html << "</details><div class=grid>";
        for (size_t idx = 0; idx < items.size(); ++idx) {
            const auto &it = items[idx];
            std::string rel = html_escape(it.rel_path);
            std::string fname = html_escape(it.path.filename().string());
            html << "<div class=card>";
            if (it.kind == MediaKind::Photo) {
                html << "<div class=thumb onclick='openLb(" << idx << ")'>"
                     << "<img loading=lazy src='/thumb/" << rel << "?key=" << token_ << "' alt='" << fname << "'></div>";
            } else {
                const char *badge = (it.kind == MediaKind::Timelapse) ? "TIMELAPSE MP4" :
                                    (it.kind == MediaKind::Gif) ? "GIF" : "VIDEO MP4";
                html << "<div class=vid onclick='openLb(" << idx << ")'><span>&#9654;</span><span>" << badge << "</span></div>";
            }
            html << "<div class=meta><div class=name>" << fname << "</div>"
                 << "<div class=sz>" << (it.size_bytes / 1024u) << " KB</div><div class=acts>";
            if (it.kind == MediaKind::Photo || it.kind == MediaKind::Gif) {
                html << "<button class=btn onclick='saveItem(" << idx << ",this)'>存相册</button>"
                     << "<a class='btn ghost' download href='/file/" << rel << "?dl=1&key=" << token_ << "'>文件</a>";
            } else {
                html << "<button class=btn onclick='openLb(" << idx << ")'>播放</button>"
                     << "<button class='btn ghost' onclick='saveItem(" << idx << ",this)'>保存</button>";
            }
            html << "</div></div></div>";
        }
        html << "</div>"
             << "<div id=lb class=lb>"
             << "<div class=lb-top><div id=lbTitle class=lb-title></div>"
             << "<button class=lb-close onclick='closeLb()'>&#10005; 关闭</button></div>"
             << "<div id=lbStage class=lb-stage>"
             << "<img id=lbImg style='display:none' alt=''>"
             << "<video id=lbVid style='display:none' controls playsinline preload=metadata></video>"
             << "</div>"
             << "<div id=lbHint class=lb-hint></div>"
             << "<div class=lb-bar>"
             << "<button class='btn ghost' onclick='stepLb(-1)'>&#8249; 上一张</button>"
             << "<button id=lbShare class=btn style='display:none' onclick='shareCur(this)'>一键存相册</button>"
             << "<a id=lbRaw class=btn target=_blank rel=noopener>打开原图</a>"
             << "<a id=lbDl class='btn ghost' download>下载文件</a>"
             << "<button class='btn ghost' onclick='stepLb(1)'>下一张 &#8250;</button>"
             << "</div></div>"
             << "<div id=toast class=toast></div>"
             << "<script>"
             << "const TOK='" << token_ << "';"
             << "const ITEMS=" << items_js.str() << ";"
             << "const IS_IOS=/iPad|iPhone|iPod/.test(navigator.userAgent)||(navigator.platform==='MacIntel'&&navigator.maxTouchPoints>1);"
             << "let CAN_SHARE=false;try{CAN_SHARE=!!(navigator.share&&navigator.canShare&&navigator.canShare({files:[new File(['x'],'a.jpg',{type:'image/jpeg'})]}));}catch(_){}"
             << "let curIdx=-1,tx0=0,ty0=0,toastT=0;"
             << "function showToast(s,ms=3200){const t=document.getElementById('toast');t.textContent=s;t.style.display='block';clearTimeout(toastT);toastT=setTimeout(()=>t.style.display='none',ms);}"
             << "(function(){const tp=document.getElementById('topTip');"
             << "if(CAN_SHARE){tp.innerHTML='点 <b>「存相册」</b> 可直接呼出系统分享菜单 → 选择 <b>「存储图像 / 存储视频」</b>（支持 8MP 与 Ultra HDR）。';}"
             << "else if(IS_IOS){tp.innerHTML='iPhone 存相册：点照片或 <b>「存相册」</b> → <b>长按高清原图</b> → 点 <b>「存储到“照片”」</b>（直存相册且保留 Ultra HDR）。';}"
             << "else{tp.innerHTML='点 <b>「存相册」</b> 直接保存原图到相册/下载目录；点击缩略图可左右滑动预览 8MP 原图。';}})();"
             << "async function shareFile(it,btn){const old=btn?btn.textContent:'';"
             << "if(btn){btn.disabled=true;btn.textContent='加载中...';}"
             << "try{const r=await fetch(it.url);if(!r.ok)throw new Error('HTTP '+r.status);"
             << "const b=await r.blob();const mime=b.type||(it.kind==='photo'?'image/jpeg':'video/mp4');"
             << "const f=new File([b],it.name,{type:mime});"
             << "await navigator.share({files:[f],title:it.name});"
             << "}catch(e){if(e&&e.name!=='AbortError'){showToast('系统分享不可用，已切换原图预览');openLb(ITEMS.indexOf(it));}}"
             << "finally{if(btn){btn.disabled=false;btn.textContent=old;}}}"
             << "function triggerDl(it){const a=document.createElement('a');a.href=it.dl;a.download=it.name;document.body.appendChild(a);a.click();a.remove();}"
             << "function saveItem(i,btn){const it=ITEMS[i];if(!it)return;"
             << "if(CAN_SHARE){shareFile(it,btn);return;}"
             << "if(it.kind==='photo'||it.kind==='gif'){"
             << "if(IS_IOS){openLb(i);return;}"
             << "triggerDl(it);showToast('已保存 '+it.name+'（可在手机相册查看）');return;}"
             << "triggerDl(it);"
             << "if(IS_IOS){showToast('已开始下载视频：在 Safari 左下角下载列表打开 → 点分享 →「存储视频」即可进相册',5000);}"
             << "else{showToast('已开始下载 '+it.name);}}"
             << "function openLb(i){if(i<0||i>=ITEMS.length)return;curIdx=i;const it=ITEMS[i];"
             << "const lb=document.getElementById('lb'),img=document.getElementById('lbImg'),vid=document.getElementById('lbVid');"
             << "const hint=document.getElementById('lbHint'),sh=document.getElementById('lbShare'),raw=document.getElementById('lbRaw'),dl=document.getElementById('lbDl');"
             << "document.getElementById('lbTitle').textContent=(i+1)+'/'+ITEMS.length+' · '+it.name+' ('+it.kb+' KB)';"
             << "raw.href=it.url;dl.href=it.dl;dl.download=it.name;"
             << "sh.style.display=CAN_SHARE?'inline-flex':'none';"
             << "raw.style.display=(!CAN_SHARE&&(it.kind==='photo'||it.kind==='gif'))?'inline-flex':'none';"
             << "vid.pause();vid.removeAttribute('src');vid.load();vid.style.display='none';"
             << "img.style.display='none';img.onload=null;img.onerror=null;"
             << "if(it.kind==='photo'||it.kind==='gif'){"
             << "hint.innerHTML='正在加载高清原图 ('+it.kb+' KB)...<small>加载完成后长按图片即可存进相册</small>';"
             << "img.onload=()=>{if(CAN_SHARE){hint.innerHTML='高清原图已就绪 · 点下方「一键存相册」或长按图片保存<small>100% 原始 8MP / Ultra HDR 字节</small>';}"
             << "else if(IS_IOS){hint.innerHTML='&#128070; 长按上方照片 → 点「存储到“照片”」<small>完整保留 8MP 分辨率、EXIF 与 iPhone Ultra HDR（左右滑可切换）</small>';}"
             << "else{hint.innerHTML='高清原图已就绪 · 长按图片或点「下载文件」保存<small>左右滑动切换上一张 / 下一张</small>';}};"
             << "img.onerror=()=>{hint.innerHTML='原图加载失败，请点下方「下载文件」重试';};"
             << "img.src=it.url;img.style.display='block';"
             << "}else{"
             << "vid.src=it.url;vid.style.display='block';"
             << "hint.innerHTML=IS_IOS?'视频预览 · 点下方「下载文件」后在 Safari 下载列表 → 分享 →「存储视频」进相册':'视频预览 · 点下方「下载文件」保存 MP4';}"
             << "lb.classList.add('open');}"
             << "function closeLb(){const vid=document.getElementById('lbVid');vid.pause();vid.removeAttribute('src');vid.load();"
             << "document.getElementById('lb').classList.remove('open');curIdx=-1;}"
             << "function stepLb(d){if(curIdx<0||!ITEMS.length)return;openLb((curIdx+d+ITEMS.length)%ITEMS.length);}"
             << "function shareCur(btn){if(curIdx>=0&&ITEMS[curIdx])shareFile(ITEMS[curIdx],btn);}"
             << "const stg=document.getElementById('lbStage');"
             << "stg.addEventListener('touchstart',e=>{if(e.touches.length===1){tx0=e.touches[0].clientX;ty0=e.touches[0].clientY;}},{passive:true});"
             << "stg.addEventListener('touchend',e=>{if(e.changedTouches.length!==1||!tx0)return;const dx=e.changedTouches[0].clientX-tx0,dy=e.changedTouches[0].clientY-ty0;tx0=0;if(Math.abs(dx)>55&&Math.abs(dx)>Math.abs(dy)*1.4){stepLb(dx<0?1:-1);}},{passive:true});"
             << "document.addEventListener('keydown',e=>{if(curIdx<0)return;if(e.key==='Escape')closeLb();else if(e.key==='ArrowLeft')stepLb(-1);else if(e.key==='ArrowRight')stepLb(1);});"
             << "async function uploadLut(){"
             << "const f=document.getElementById('lutFile').files[0];"
             << "const m=document.getElementById('lutMsg');"
             << "if(!f){m.textContent='Please choose a .cube file first.';return;}"
             << "m.textContent='Uploading '+f.name+'...';"
             << "try{const r=await fetch('/upload-lut?name='+encodeURIComponent(f.name)+'&key='+TOK,{method:'POST',body:f});"
             << "const j=await r.json();"
             << "if(j.ok){m.textContent='Saved '+j.name+' ('+j.dim+'^3)! Close QR screen on camera to use.';setTimeout(()=>location.reload(),900);}"
             << "else{m.style.color='#ff5e84';m.textContent='Error: '+(j.error||r.status);}}"
             << "catch(e){m.style.color='#ff5e84';m.textContent='Upload failed: '+e;}}"
             << "async function delLut(n){if(!confirm('Delete '+n+'?'))return;"
             << "const r=await fetch('/delete-lut?name='+encodeURIComponent(n)+'&key='+TOK,{method:'POST'});"
             << "const j=await r.json();if(j.ok)location.reload();else alert(j.error||'Failed');}"
             << "</script></body></html>";
        send_simple_response(client_fd, "200 OK", "text/html; charset=utf-8",
                             (method == "HEAD") ? "" : html.str(), set_cookie);
        return;
    }

    // 2. Helper to strictly resolve /file/<rel> or /thumb/<rel> inside canonical_root_
    auto resolve_safe = [&](std::string_view prefix) -> std::optional<std::filesystem::path> {
        if (!path_part.starts_with(prefix)) return std::nullopt;
        std::string rel = url_decode(path_part.substr(prefix.size()));
        if (rel.empty() || rel.find("..") != std::string::npos || rel[0] == '/') return std::nullopt;
        std::error_code ec;
        std::filesystem::path cand = std::filesystem::weakly_canonical(canonical_root_ / rel, ec);
        if (ec || !std::filesystem::is_regular_file(cand, ec)) return std::nullopt;
        std::string cand_s = cand.string();
        std::string root_s = canonical_root_.string();
        if (!root_s.empty() && root_s.back() != '/') root_s.push_back('/');
        if (!cand_s.starts_with(root_s)) return std::nullopt;
        if (cand.filename().string().starts_with(".")) return std::nullopt;
        return cand;
    };

    // 3. Thumbnail endpoint (/thumb/<rel>)
    if (auto p = resolve_safe("/thumb/")) {
        std::vector<uint8_t> jpg;
        if (make_jpeg_thumbnail_bytes(*p, 360, 270, jpg, 78)) {
            std::ostringstream hdr;
            hdr << "HTTP/1.1 200 OK\r\n"
                << "Content-Type: image/jpeg\r\n"
                << "Content-Length: " << jpg.size() << "\r\n"
                << "Cache-Control: private, max-age=300\r\n"
                << "Connection: close\r\n\r\n";
            std::string hs = hdr.str();
            if (send_all(client_fd, hs.data(), hs.size()) && method != "HEAD") {
                send_all(client_fd, jpg.data(), jpg.size());
            }
            return;
        }
        send_simple_response(client_fd, "404 Not Found", "text/plain", "Thumbnail unavailable\n");
        return;
    }

    // 4. Full-res streaming file endpoint (/file/<rel>) — 64 KB chunks + RFC 7233 byte-Range (iOS Safari MP4!)
    if (auto p = resolve_safe("/file/")) {
        std::error_code ec;
        uint64_t fsz = std::filesystem::file_size(*p, ec);
        std::ifstream in(*p, std::ios::binary);
        if (ec || !in) {
            send_simple_response(client_fd, "404 Not Found", "text/plain", "File unreadable\n");
            return;
        }
        bool force_dl = (extract_query_param(query_part, "dl") == "1");
        uint64_t r_start = 0, r_end = (fsz > 0) ? (fsz - 1u) : 0u;
        int range_rc = 0;
        if (!force_dl) {
            std::string range_hdr = extract_header(headers, "range");
            range_rc = parse_byte_range(range_hdr, fsz, r_start, r_end);
            if (range_rc < 0) {
                std::ostringstream err_hdr;
                err_hdr << "Content-Range: bytes */" << fsz << "\r\n";
                send_simple_response(client_fd, "416 Range Not Satisfiable", "text/plain",
                                     "Range Not Satisfiable\n", err_hdr.str());
                return;
            }
        }
        uint64_t send_len = (fsz == 0) ? 0u : (r_end - r_start + 1u);
        std::ostringstream hdr;
        hdr << "HTTP/1.1 " << ((range_rc == 1) ? "206 Partial Content" : "200 OK") << "\r\n"
            << "Content-Type: " << content_type_for(*p) << "\r\n"
            << "Accept-Ranges: bytes\r\n"
            << "Content-Length: " << send_len << "\r\n"
            << "Cache-Control: private, max-age=60\r\n"
            << "Connection: close\r\n";
        if (range_rc == 1) {
            hdr << "Content-Range: bytes " << r_start << "-" << r_end << "/" << fsz << "\r\n";
        }
        if (force_dl) {
            hdr << "Content-Disposition: attachment; filename=\"" << p->filename().string() << "\"\r\n";
        } else {
            hdr << "Content-Disposition: inline; filename=\"" << p->filename().string() << "\"\r\n";
        }
        hdr << "\r\n";
        std::string hs = hdr.str();
        if (!send_all(client_fd, hs.data(), hs.size()) || method == "HEAD" || send_len == 0) return;

        if (r_start > 0) {
            in.seekg(static_cast<std::streamoff>(r_start), std::ios::beg);
            if (!in) return;
        }
        std::vector<char> chunk(65536);
        uint64_t remaining = send_len;
        while (remaining > 0 && in && running_.load()) {
            size_t want = static_cast<size_t>(std::min<uint64_t>(chunk.size(), remaining));
            in.read(chunk.data(), static_cast<std::streamsize>(want));
            std::streamsize got = in.gcount();
            if (got <= 0) break;
            if (!send_all(client_fd, chunk.data(), static_cast<size_t>(got))) break;
            remaining -= static_cast<uint64_t>(got);
        }
        return;
    }

    send_simple_response(client_fd, "404 Not Found", "text/plain", "Not Found\n");
}

void WifiShareServer::draw_overlay(Canvas &c, bool offer_live) const {
    c.leatherette(0, 0, c.w, c.h);
    c.brushed_silver(0, 0, c.w, 16);
    c.rect(5, 5, 5, 5, palette::kFujiRed);
    c.text(14, 4, "WI-FI QR SHARE", palette::kDarkText);
    c.text3(c.w - 64u, 6, "W / ESC CLOSE", palette::kSilverEdge);

    if (!error_.empty()) {
        c.text(8, 38, "SHARE START FAILED", palette::kMagenta);
        c.text(8, 56, error_.substr(0, 44), palette::kPaper);
        return;
    }

    if (host_port_.starts_with("127.0.0.1:")) {
        c.text(8, 36, "NO WI-FI CONNECTION", palette::kMagenta);
        c.text(8, 56, "CONNECT TO WI-FI THEN PRESS W", palette::kPaper);
        if (offer_live) c.text(8, 76, "L: LIVE   P: PAIR S3", palette::kMint);
        return;
    }

    // Draw crisp integer-scaled QR code with white quiet zone on left side
    const int avail = static_cast<int>(c.h) - 22;
    const int quiet = 2;
    const int total_mod = qr_.size + quiet * 2;
    const int scale = std::max(1, avail / std::max(1, total_mod));
    const int box = total_mod * scale;
    const int qx = 6;
    const int qy = 18 + std::max(0, (avail - box) / 2);

    c.rect(static_cast<uint32_t>(qx), static_cast<uint32_t>(qy),
           static_cast<uint32_t>(box), static_cast<uint32_t>(box), pack565(255, 255, 255));
    for (int my = 0; my < qr_.size; ++my) {
        for (int mx = 0; mx < qr_.size; ++mx) {
            if (qr_.at(mx, my)) {
                c.rect(static_cast<uint32_t>(qx + (mx + quiet) * scale),
                       static_cast<uint32_t>(qy + (my + quiet) * scale),
                       static_cast<uint32_t>(scale),
                       static_cast<uint32_t>(scale), 0);
            }
        }
    }

    const uint32_t tx = static_cast<uint32_t>(qx + box + 10);
    c.text(tx, 24, "SCAN ON PHONE", palette::kMint);
    c.text(tx, 42, host_port_, palette::kPaper);
    c.text(tx, 64, "SAME WI-FI LAN", palette::kMuted);
    c.text(tx, 80, "DOWNLOAD MEDIA", palette::kMuted);
    c.text(tx, 96, "UPLOAD .CUBE LUT", palette::kMint);
    c.text(tx, 122, offer_live ? "L:LIVE P:PAIR" : "TOKEN PROTECTED", palette::kAmber);
    c.text(tx, 140, "QR V" + std::to_string(qr_.version) + " " + std::to_string(qr_.size) + "X" + std::to_string(qr_.size), palette::kMuted);
}

void WifiShareServer::draw_pair_overlay(Canvas &c) const {
    const PairSnapshot snap = pair_snapshot();
    c.leatherette(0, 0, c.w, c.h);
    c.brushed_silver(0, 0, c.w, 16);
    c.rect(5, 5, 5, 5, palette::kLedGreen);
    c.text(14, 4, "PAIR STICKS3", palette::kDarkText);
    c.text3(c.w - 52u, 6, "ESC CANCEL", palette::kSilverEdge);

    auto center_text = [&](uint32_t y, std::string_view txt, uint16_t col, uint32_t scale = 1u) {
        const uint32_t w = Canvas::text_width(txt, scale);
        c.text((c.w > w) ? (c.w - w) / 2u : 4u, y, txt, col, scale);
    };

    if (snap.phase == PairPhase::StartingAp) {
        center_text(58, "STARTING PAIR HOTSPOT...", palette::kAmber);
        center_text(82, "HOLD KEY2 ON STICKS3 TO PAIR", palette::kMuted);
        return;
    }
    if (snap.phase == PairPhase::WaitingPeer) {
        center_text(34, "WAITING FOR STICKS3...", palette::kMint);
        if (!snap.pair_ap_ssid.empty()) {
            center_text(58, snap.pair_ap_ssid, palette::kPaper);
        }
        char tbuf[32];
        std::snprintf(tbuf, sizeof(tbuf), "TIMEOUT %dS", std::max(0, snap.seconds_left));
        center_text(82, tbuf, palette::kAmber);
        center_text(112, "POWER ON STICKS3 (OR HOLD K2)", palette::kMuted);
        center_text(132, "AUTO-DISCOVERS NEARBY CAMERA", palette::kMuted);
        return;
    }
    if (snap.phase == PairPhase::ConfirmCode) {
        center_text(26, "MATCH CODE ON STICKS3", palette::kMint);
        char cbuf[16];
        std::snprintf(cbuf, sizeof(cbuf), "%04u", static_cast<unsigned>(snap.sas_code));
        c.bevel_box(84, 44, 152, 46, palette::kBodyBlack, palette::kLedGreen, palette::kSilverEdge, true);
        center_text(56, cbuf, palette::kLedGreen, 3u);
        center_text(104, "ENTER: CONFIRM PAIR", palette::kPaper);
        center_text(126, "ESC: REJECT & CANCEL", palette::kMuted);
        return;
    }
    if (snap.phase == PairPhase::Approved) {
        center_text(64, "SENDING CREDENTIALS...", palette::kMint);
        return;
    }
    if (snap.phase == PairPhase::Done) {
        center_text(58, "PAIRED!", palette::kLedGreen, 2u);
        center_text(94, "STARTING DIRECT LIVE...", palette::kPaper);
        return;
    }
    center_text(48, "PAIRING FAILED", palette::kMagenta);
    center_text(74, snap.error.empty() ? "CHECK FILMBOX-DIRECT" : snap.error.substr(0, 44), palette::kPaper);
    center_text(110, "PRESS ESC TO CLOSE", palette::kMuted);
}

}  // namespace fb
