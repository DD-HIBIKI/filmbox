#pragma once
#include <stdint.h>
#include <string.h>

#if defined(ARDUINO)
#include <lwip/sockets.h>
#include <unistd.h>
#elif !defined(_WIN32)
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace vfproto {

struct Endpoint {
    char host[16] = {};
    uint16_t port = 0;
    char key[65] = {};

    void set(const char *ip, uint16_t p, const char *token) {
        if (!ip || !*ip || strlen(ip) >= sizeof(host) ||
            !token || !*token || strlen(token) >= sizeof(key)) {
            return;
        }
        strcpy(host, ip);
        port = p;
        strcpy(key, token);
    }
};

// FilmBox replies to queries from ephemeral ports directly as well as via multicast.
// Never binds port 5353 so ArduinoOTA / ESPmDNS can run alongside without conflict.
static const char query[] =
    "\0\0\0\0\0\1\0\0\0\0\0\0"
    "\x08_filmbox\x04_tcp\x05local\0\0\x0c\0\x01";

inline uint16_t u16(const uint8_t *p) {
    return static_cast<uint16_t>((uint16_t(p[0]) << 8) | p[1]);
}

// Parse uncompressed SRV/TXT answer records emitted by the FilmBox responder.
// Uses the actual reply sender address rather than an unrelated cached A record.
inline bool parseReply(const uint8_t *data, size_t size, const char *sender, Endpoint &out) {
    static const char instance[] = "\x07" "filmbox\x08_filmbox\x04_tcp\x05local";
    if (size < 12 || !(data[2] & 0x80) || u16(data + 4) != 0) return false;
    const uint8_t *p = data + 12, *end = data + size;
    bool live = false, version = false;
    uint16_t port = 0;
    char token[25] = {};
    for (unsigned n = u16(data + 6); n; --n) {
        const auto *name = p;
        while (p < end && *p) {
            const unsigned len = *p++;
            if (len > 63 || static_cast<size_t>(end - p) < len) return false;
            p += len;
        }
        if (end - p < 11) return false;
        ++p;
        const bool ours = (p - name == static_cast<ptrdiff_t>(sizeof(instance))) &&
                          !memcmp(name, instance, sizeof(instance));
        const unsigned type = u16(p), len = u16(p + 8);
        p += 10;
        if (static_cast<size_t>(end - p) < len) return false;
        const auto *next = p + len;
        if (ours && type == 33 && len >= 7) port = u16(p + 4);
        if (ours && type == 16) {
            while (p < next) {
                const unsigned count = *p++;
                if (static_cast<size_t>(next - p) < count) return false;
                if (count == 4 && !memcmp(p, "vf=2", 4)) version = true;
                if (count == 6 && !memcmp(p, "live=1", 6)) live = true;
                if (count == 28 && !memcmp(p, "key=", 4)) memcpy(token, p + 4, 24);
                p += count;
            }
        }
        p = next;
    }
    if (!version || !live || !port || strlen(token) != 24 ||
        strspn(token, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_") != 24) {
        return false;
    }
    out.set(sender, port, token);
    return out.port != 0;
}

#if defined(ARDUINO) || !defined(_WIN32)
// Caller supplies a cancellable 10 ms wait. Direct lookup is only a hint:
// a missed response always falls back to multicast (including after DHCP).
template <typename Wait>
bool discover(Endpoint &out, uint32_t hint, Wait wait) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return false;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(5353);
    bool found = false;
    for (int tick = hint ? 0 : 18; tick < 84 && !found; ++tick) {
        if (tick == 0 || tick == 18 || tick == 50) {
            addr.sin_addr.s_addr = tick == 0 ? hint : inet_addr("224.0.0.251");
            sendto(fd, query, sizeof(query) - 1, MSG_DONTWAIT,
                   reinterpret_cast<const sockaddr *>(&addr), sizeof(addr));
        }
        if (!wait()) break;
        sockaddr_in from{};
        socklen_t len = sizeof(from);
        uint8_t buf[768];
        int n = recvfrom(fd, buf, sizeof(buf), MSG_DONTWAIT,
                         reinterpret_cast<sockaddr *>(&from), &len);
        char ip[INET_ADDRSTRLEN];
        if (n > 0 && from.sin_port == htons(5353) &&
            inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip))) {
            found = parseReply(buf, static_cast<size_t>(n), ip, out);
        }
    }
    close(fd);
    return found;
}
#endif

inline float offset(float raw) {
    return raw < -30.0f ? -30.0f : (raw > 30.0f ? 30.0f : raw);
}

}  // namespace vfproto
