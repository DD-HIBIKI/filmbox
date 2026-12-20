#pragma once
#include <stdint.h>
#include <string.h>

#ifdef _WIN32
#define VF_HEADER_CMP _strnicmp
#else
#include <strings.h>
#define VF_HEADER_CMP strncasecmp
#endif

namespace vfhud {

// Optional per-part HTTP headers emitted by FilmBox LIVE.
// Reset on each frame so expired notices or recovered battery warnings never linger.
struct Metadata {
    char notice[27] = {};
    int battery = -1;

    void parse(const char *line) {
        static const char hint[] = "X-FilmBox-Notice: ";
        static const char low[] = "X-FilmBox-Battery: ";
        if (!VF_HEADER_CMP(line, hint, sizeof(hint) - 1)) {
            const char *s = line + sizeof(hint) - 1;
            const size_t n = strlen(s);
            if (!n || n >= sizeof(notice)) return;
            for (size_t i = 0; i < n; ++i) {
                const char c = s[i];
                if (!(c >= 'A' && c <= 'Z') && !(c >= '0' && c <= '9') &&
                    c != ' ' && c != '+' && c != '-' && c != '.') {
                    return;
                }
            }
            memcpy(notice, s, n + 1);
        } else if (!VF_HEADER_CMP(line, low, sizeof(low) - 1)) {
            const char *s = line + sizeof(low) - 1;
            if (!*s || strlen(s) > 2) return;
            int pct = 0;
            while (*s) {
                if (*s < '0' || *s > '9') return;
                pct = pct * 10 + *s++ - '0';
            }
            if (pct <= 20) battery = pct;
        }
    }
};

// Debounced instant-press shutter key (KEY1, GPIO11): triggers immediately on press edge.
struct ShutterButton {
    static constexpr uint32_t kDebounceMs = 25;
    bool armed = false;
    bool raw = false;
    bool stable = false;
    bool pending = false;
    uint32_t changedAt = 0;

    bool sample(bool pressed, uint32_t now) {
        if (!armed) {
            if (!pressed) {
                armed = true;
                raw = stable = pending = false;
            }
            return false;
        }
        if (pressed != raw) {
            raw = pressed;
            changedAt = now;
            pending = true;
        }
        if (pending && (now - changedAt) >= kDebounceMs) {
            pending = false;
            if (raw != stable) {
                stable = raw;
                if (stable) return true;
            }
        }
        return false;
    }
};

// Side utility button (KEY2, GPIO12) - replaces the removed external joystick HAT:
//   - Short press (< 550 ms on release): toggle electronic level guide
//   - Long press  (>= 550 ms while held): toggle clean view (hide/show all overlays)
enum class SideAction { None, ToggleLevel, ToggleClean };

struct SideButton {
    static constexpr uint32_t kMinPressMs = 35;
    static constexpr uint32_t kLongPressMs = 550;
    bool armed = false;
    bool down = false;
    bool longFired = false;
    uint32_t started = 0;

    SideAction sample(bool pressed, uint32_t now) {
        if (!armed) {
            armed = !pressed;  // ignore button held during power-on
            return SideAction::None;
        }
        if (!down && pressed) {
            down = true;
            longFired = false;
            started = now;
            return SideAction::None;
        }
        if (down) {
            const uint32_t elapsed = now - started;
            if (!pressed) {
                down = false;
                if (!longFired && elapsed >= kMinPressMs) {
                    return SideAction::ToggleLevel;
                }
                return SideAction::None;
            }
            if (!longFired && elapsed >= kLongPressMs) {
                longFired = true;
                return SideAction::ToggleClean;
            }
        }
        return SideAction::None;
    }

    void cancel() {
        armed = false;
        down = false;
        longFired = false;
    }
};

// Both onboard keys (KEY1 + KEY2) held together for 1.5 s enters wireless pairing mode.
struct ComboHold {
    static constexpr uint32_t kHoldMs = 1500;
    bool down = false;
    bool fired = false;
    uint32_t started = 0;

    bool sample(bool bothPressed, uint32_t now) {
        if (!bothPressed) {
            down = false;
            fired = false;
            return false;
        }
        if (!down) {
            down = true;
            fired = false;
            started = now;
            return false;
        }
        if (!fired && (now - started) >= kHoldMs) {
            fired = true;
            return true;
        }
        return false;
    }
};

}  // namespace vfhud

#undef VF_HEADER_CMP
