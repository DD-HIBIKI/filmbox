#pragma once
#include <stdint.h>
#include <stdio.h>
#include <string.h>

namespace vfnet {

constexpr char camera[] = "10.77.53.1";
constexpr uint8_t channel = 6;

// Provision once over USB (`VF DIRECT <ssid> <psk>`).
// Stored in NVS `net_cfg/fb_direct`, independent of home LAN Wi-Fi and per-session MJPEG keys.
struct Pair {
    char ssid[17] = {};
    char psk[33] = {};

    bool parse(const char *value) {
        Pair candidate;
        char extra;
        if (!value || sscanf(value, "%16[A-Za-z0-9-] %32[A-Za-z0-9_-]%c",
                             candidate.ssid, candidate.psk, &extra) != 2 ||
            strncmp(candidate.ssid, "FilmBox-", 8) || strlen(candidate.ssid) != 16 ||
            strlen(candidate.psk) != 32 || value[16] != ' ') {
            return false;
        }
        *this = candidate;
        return true;
    }
};

inline bool retryDue(bool direct, uint32_t elapsed) {
    // Allow association and mDNS discovery to finish before flipping between LAN and direct AP.
    return elapsed >= (direct ? 8000u : 3200u);
}

}  // namespace vfnet
