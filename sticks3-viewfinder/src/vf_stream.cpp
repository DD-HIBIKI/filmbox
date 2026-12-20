#include "vf_stream.h"
#include "vf_axes.h"
#include "vf_direct.h"
#include "vf_hud.h"
#include "vf_level.h"
#include "vf_pair_crypto.h"
#include "vf_protocol.h"

#include <M5Unified.h>
#include <WiFi.h>
#include <esp_random.h>
#include <esp_rom_tjpgd.h>
#include <esp_sleep.h>
#include <lwip/sockets.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace vf {
namespace {

constexpr int W = 135, H = 240;          // physical ST7789 portrait buffer
constexpr int VW = H, VH = W;            // waist-level landscape view (240x135, rotated 90 deg CW)
constexpr int VF_ROTATE = 90;
static_assert(VF_ROTATE == 90 || VF_ROTATE == 270, "portrait mount");
constexpr size_t kMaxJpeg = 64 * 1024;
constexpr uint16_t kFilmBoxPort = 8765;

constexpr int kBtnKey1 = 11;             // Front button (GPIO11): instant shutter / cancel pairing
constexpr int kBtnKey2 = 12;             // Side button  (GPIO12): short=level, long=clean HUD
constexpr uint8_t kDefaultBright = 76;
constexpr uint8_t kDimBright = 24;
constexpr uint32_t kIdleDimMs = 120000;      // Dim screen after 2 min of NO SIGNAL + no input
constexpr uint32_t kIdlePowerOffMs = 600000; // Power off after 10 min on battery with NO SIGNAL

// -------- Persistent config & shared endpoint state --------
std::mutex configMutex;
vfproto::Endpoint connected;
vfproto::Endpoint pendingShot;
vfnet::Pair directPair;
std::atomic<bool> hasDirect{false};
std::atomic<bool> pairingMode{false};
std::atomic<bool> pairCancelReq{false};
std::atomic<bool> netReconfig{false};
std::atomic<uint8_t> targetFps{15};
std::atomic<uint8_t> userBright{kDefaultBright};
std::atomic<int> desiredBright{kDefaultBright};
uint8_t appliedBright = 0;

// -------- Worker lifecycle & stats --------
std::atomic<bool> enabled{false};
std::atomic<bool> stopping{false};
std::atomic<bool> workerDone{true};
std::atomic<bool> shutterDone{true};
bool startRequested = false;
uint32_t lastStatsMs = 0;
unsigned framesCount = 0, decodeUs = 0, displayUs = 0;
std::atomic<uint32_t> lastFrameMs{0};
uint32_t lastInputMs = 0;
bool dimmed = false;
uint16_t *standbyBuf = nullptr;

// -------- Viewfinder HUD & IMU state shared between loop (Core 0) and worker (Core 1) --------
std::atomic<bool> levelOn{false};
std::atomic<bool> cleanView{false};
std::atomic<int> rollQ{0}, pitchQ{0}, flatXQ{0}, flatYQ{0};
std::atomic<int> portraitDir{0};
std::atomic<uint8_t> poseFlags{0};  // bit0 valid, bit1 locked, bit2 overhead
std::atomic<int> batteryPct{-1};
std::atomic<int> batteryMv{0};
std::atomic<bool> charging{false};
std::atomic<uint32_t> blackoutUntil{0};
std::atomic<uint32_t> toastUntil{0};
std::atomic<int> toastKind{0};      // 1 = shutter request failed, 2 = camera busy
std::atomic<bool> shotPending{false};
std::atomic<bool> shotInFlight{false};
std::atomic<bool> savingActive{false};

enum { kPoseValid = 1, kPoseLocked = 2, kPoseOverhead = 4 };

vflevel::AxisMap axisMap;
float rollOffsetDeg = 0.0f, pitchOffsetDeg = 0.0f;
vflevel::Fusion fusion;
uint32_t fusionLastUs = 0;

// -------- Crisp 3x5 micro bitmap font --------
struct Font {
    static constexpr uint16_t glyphDef(int a, int b, int c, int d, int e) {
        return static_cast<uint16_t>((a << 12) | (b << 9) | (c << 6) | (d << 3) | e);
    }
    static uint16_t glyph(char ch) {
        if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
        switch (ch) {
            case '0': return glyphDef(7,5,5,5,7);
            case '1': return glyphDef(2,6,2,2,7);
            case '2': return glyphDef(7,1,7,4,7);
            case '3': return glyphDef(7,1,7,1,7);
            case '4': return glyphDef(5,5,7,1,1);
            case '5': return glyphDef(7,4,7,1,7);
            case '6': return glyphDef(7,4,7,5,7);
            case '7': return glyphDef(7,1,2,2,2);
            case '8': return glyphDef(7,5,7,5,7);
            case '9': return glyphDef(7,5,7,1,7);
            case '%': return glyphDef(5,1,2,4,5);
            case '+': return glyphDef(0,2,7,2,0);
            case '-': return glyphDef(0,0,7,0,0);
            case '.': return glyphDef(0,0,0,0,2);
            case ':': return glyphDef(0,2,0,2,0);
            case '/': return glyphDef(1,1,2,4,4);
            case '>': return glyphDef(4,2,1,2,4);
            case '!': return glyphDef(2,2,2,0,2);
            case 'A': return glyphDef(7,5,7,5,5);
            case 'B': return glyphDef(6,5,6,5,6);
            case 'C': return glyphDef(7,4,4,4,7);
            case 'D': return glyphDef(6,5,5,5,6);
            case 'E': return glyphDef(7,4,7,4,7);
            case 'F': return glyphDef(7,4,7,4,4);
            case 'G': return glyphDef(7,4,5,5,7);
            case 'H': return glyphDef(5,5,7,5,5);
            case 'I': return glyphDef(7,2,2,2,7);
            case 'J': return glyphDef(7,1,1,5,7);
            case 'K': return glyphDef(5,5,6,5,5);
            case 'L': return glyphDef(4,4,4,4,7);
            case 'M': return glyphDef(5,7,7,5,5);
            case 'N': return glyphDef(5,7,7,5,5);
            case 'O': return glyphDef(7,5,5,5,7);
            case 'P': return glyphDef(7,5,7,4,4);
            case 'Q': return glyphDef(7,5,5,7,1);
            case 'R': return glyphDef(6,5,6,5,5);
            case 'S': return glyphDef(7,4,7,1,7);
            case 'T': return glyphDef(7,2,2,2,2);
            case 'U': return glyphDef(5,5,5,5,7);
            case 'V': return glyphDef(5,5,5,5,2);
            case 'W': return glyphDef(5,5,7,7,5);
            case 'X': return glyphDef(5,5,2,5,5);
            case 'Y': return glyphDef(5,5,2,2,2);
            case 'Z': return glyphDef(7,1,2,4,7);
            case '?': return glyphDef(7,1,3,0,2);
            case ' ': default: return 0;
        }
    }
    static int textWidth(const char *s, int scale) {
        const int n = static_cast<int>(strlen(s));
        return n > 0 ? n * 4 * scale - scale : 0;
    }
};

template <bool View>
struct Canvas {
    uint16_t *px;
    enum : int { CW = View ? VW : W, CH = View ? VH : H };
    static constexpr uint16_t rgb(int r, int g, int b) {
        return static_cast<uint16_t>(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
    }
    inline void put(int x, int y, uint16_t c) {
        if (static_cast<unsigned>(x) >= static_cast<unsigned>(CW) ||
            static_cast<unsigned>(y) >= static_cast<unsigned>(CH)) return;
        if (View) px[x * W + (W - 1 - y)] = c;
        else px[y * W + x] = c;
    }
    void fillRect(int x, int y, int w, int h, uint16_t c) {
        if (x < 0) { w += x; x = 0; }
        if (y < 0) { h += y; y = 0; }
        if (x + w > CW) w = CW - x;
        if (y + h > CH) h = CH - y;
        if (w <= 0 || h <= 0) return;
        if (!View) {
            for (int yy = 0; yy < h; ++yy) {
                uint16_t *row = px + (y + yy) * W + x;
                for (int xx = 0; xx < w; ++xx) row[xx] = c;
            }
        } else {
            for (int yy = 0; yy < h; ++yy)
                for (int xx = 0; xx < w; ++xx) put(x + xx, y + yy, c);
        }
    }
    void hline(int x0, int x1, int y, uint16_t c) {
        if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
        fillRect(x0, y, x1 - x0 + 1, 1, c);
    }
    void vline(int x, int y0, int y1, uint16_t c) {
        if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
        fillRect(x, y0, 1, y1 - y0 + 1, c);
    }
    void frame(int x, int y, int w, int h, uint16_t c) {
        hline(x, x + w - 1, y, c);
        hline(x, x + w - 1, y + h - 1, c);
        vline(x, y, y + h - 1, c);
        vline(x + w - 1, y, y + h - 1, c);
    }
    void line(int x0, int y0, int x1, int y1, uint16_t c) {
        int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
        int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
        int err = dx + dy;
        for (int n = 0; n < 400; ++n) {
            put(x0, y0, c);
            if (x0 == x1 && y0 == y1) break;
            const int e2 = 2 * err;
            if (e2 >= dy) { err += dy; x0 += sx; }
            if (e2 <= dx) { err += dx; y0 += sy; }
        }
    }
    void circle(int cx, int cy, int r, uint16_t c) {
        int x = r, y = 0, err = 1 - r;
        while (x >= y) {
            put(cx + x, cy + y, c); put(cx + y, cy + x, c);
            put(cx - y, cy + x, c); put(cx - x, cy + y, c);
            put(cx - x, cy - y, c); put(cx - y, cy - x, c);
            put(cx + y, cy - x, c); put(cx + x, cy - y, c);
            ++y;
            if (err < 0) err += 2 * y + 1;
            else { --x; err += 2 * (y - x) + 1; }
        }
    }
    void text(int x, int y, const char *s, uint16_t c, int scale = 1) {
        for (; *s; ++s) {
            const uint16_t g = Font::glyph(*s);
            if (g) {
                for (int row = 0; row < 5; ++row) {
                    const int bits = (g >> (12 - row * 3)) & 7;
                    for (int col = 0; col < 3; ++col) {
                        if (bits & (4 >> col))
                            fillRect(x + col * scale, y + row * scale, scale, scale, c);
                    }
                }
            }
            x += 4 * scale;
        }
    }
    void centerText(int y, const char *s, uint16_t c, int scale = 1) {
        const int w = Font::textWidth(s, scale);
        text((CW - w) / 2, y, s, c, scale);
    }
};

void syncBrightness() {
    const int want = desiredBright.load();
    if (want != appliedBright) {
        appliedBright = static_cast<uint8_t>(want);
        M5.Display.setBrightness(appliedBright);
    }
}

void drawBatteryBadge(Canvas<true> &g) {
    constexpr uint16_t kShadow = Canvas<true>::rgb(12, 14, 18);
    constexpr uint16_t kPaper = Canvas<true>::rgb(235, 235, 225);
    constexpr uint16_t kGreen = Canvas<true>::rgb(60, 230, 110);
    constexpr uint16_t kRed = Canvas<true>::rgb(255, 70, 60);

    const int pct = batteryPct.load();
    if (pct < 0) return;
    const int bx = 6, by = 5, bw = 24, bh = 11;
    const bool low = pct <= 20;
    const uint16_t bc = low ? kRed : kGreen;
    g.fillRect(bx - 1, by - 1, bw + 4, bh + 2, kShadow);
    g.frame(bx, by, bw, bh, low ? kRed : kPaper);
    g.fillRect(bx + bw, by + 3, 2, 5, low ? kRed : kPaper);
    const int fillW = (bw - 4) * pct / 100;
    g.fillRect(bx + 2, by + 2, fillW, bh - 4, bc);
    char txt[24];
    snprintf(txt, sizeof(txt), "%d%%%s", pct, charging.load() ? "+" : "");
    g.text(bx + bw + 5, by - 1, txt, low ? kRed : kPaper, 2);
}

void renderStatusInto(uint16_t *buf, const char *title, const char *subtitle,
                      int progressPct, const char *footer = nullptr) {
    if (!buf) return;
    memset(buf, 0, W * H * sizeof(uint16_t));
    Canvas<true> g{buf};
    constexpr uint16_t kPaper = Canvas<true>::rgb(235, 235, 225);
    constexpr uint16_t kSilver = Canvas<true>::rgb(150, 156, 166);
    constexpr uint16_t kDim = Canvas<true>::rgb(96, 102, 112);
    constexpr uint16_t kAmber = Canvas<true>::rgb(246, 186, 68);
    constexpr uint16_t kGreen = Canvas<true>::rgb(60, 230, 110);
    constexpr uint16_t kGunmetal = Canvas<true>::rgb(54, 58, 66);

    drawBatteryBadge(g);
    g.text(VW - 6 - Font::textWidth("FILMBOX", 1), 8, "FILMBOX", kAmber, 1);
    g.hline(6, VW - 7, 21, kGunmetal);

    if (title && *title) {
        g.centerText(subtitle ? 46 : 56, title, kPaper, 2);
    }
    if (subtitle && *subtitle) {
        g.centerText(70, subtitle, kSilver, 1);
    }
    if (progressPct >= 0) {
        const int pct = progressPct > 100 ? 100 : progressPct;
        const int bx = 40, by = 86, bw = VW - 80, bh = 10;
        g.frame(bx, by, bw, bh, kSilver);
        const int fw = (bw - 4) * pct / 100;
        if (fw > 0) g.fillRect(bx + 2, by + 2, fw, bh - 4, kGreen);
    }

    g.hline(6, VW - 7, VH - 17, kGunmetal);
    g.centerText(VH - 11, footer ? footer : "K1:SHOT  K2:LVL  HOLD K2:HUD", kDim, 1);
}

void renderPairCodeInto(uint16_t *buf, uint32_t sasCode, const char *apSsid) {
    if (!buf) return;
    memset(buf, 0, W * H * sizeof(uint16_t));
    Canvas<true> g{buf};
    constexpr uint16_t kPaper = Canvas<true>::rgb(235, 235, 225);
    constexpr uint16_t kSilver = Canvas<true>::rgb(150, 156, 166);
    constexpr uint16_t kGreen = Canvas<true>::rgb(60, 230, 110);
    constexpr uint16_t kAmber = Canvas<true>::rgb(246, 186, 68);
    constexpr uint16_t kPanel = Canvas<true>::rgb(18, 22, 26);
    constexpr uint16_t kGunmetal = Canvas<true>::rgb(54, 58, 66);

    drawBatteryBadge(g);
    g.text(VW - 6 - Font::textWidth("PAIRING", 1), 8, "PAIRING", kGreen, 1);
    g.hline(6, VW - 7, 21, kGunmetal);

    g.centerText(28, "CONFIRM ON CAMERA", kPaper, 1);
    char codeStr[8];
    snprintf(codeStr, sizeof(codeStr), "%04u", static_cast<unsigned>(sasCode));
    g.fillRect(58, 42, 124, 38, kPanel);
    g.frame(58, 42, 124, 38, kGreen);
    g.centerText(51, codeStr, kGreen, 4);

    if (apSsid && *apSsid) {
        g.centerText(88, apSsid, kSilver, 1);
    }
    g.centerText(102, "PRESS ENTER ON CPZ", kAmber, 1);
    g.hline(6, VW - 7, VH - 17, kGunmetal);
    g.centerText(VH - 11, hasDirect.load() ? "K1: CANCEL PAIRING" : "WAITING FOR CAMERA...", kSilver, 1);
}

// -------- Multi-axis electronic level overlay (landscape, portrait +-90, overhead) --------
void drawLevel(Canvas<true> &g, int noticeEnd) {
    if (!levelOn.load()) return;
    const uint8_t flags = poseFlags.load();
    if (!(flags & kPoseValid)) return;
    const bool locked = (flags & kPoseLocked) != 0;
    const bool overhead = (flags & kPoseOverhead) != 0;
    const int pdir = portraitDir.load();
    const float roll = rollQ.load() / 1000.0f;
    const float pitch = pitchQ.load() / 1000.0f;
    const float fx = flatXQ.load() / 1000.0f;
    const float fy = flatYQ.load() / 1000.0f;

    constexpr uint16_t kShadow = Canvas<true>::rgb(12, 14, 18);
    constexpr uint16_t kPaper = Canvas<true>::rgb(235, 235, 225);
    constexpr uint16_t kGreen = Canvas<true>::rgb(60, 230, 110);
    constexpr uint16_t kAmber = Canvas<true>::rgb(255, 170, 40);
    constexpr uint16_t kSilver = Canvas<true>::rgb(160, 165, 170);
    constexpr uint16_t kGunmetal = Canvas<true>::rgb(70, 74, 80);
    constexpr uint16_t kPanel = Canvas<true>::rgb(18, 20, 24);

    const int cx = VW / 2, cy = VH / 2;
    auto shadowLine = [&](int x0, int y0, int x1, int y1, uint16_t c, int sdx = 0, int sdy = 1) {
        g.line(x0 + sdx, y0 + sdy, x1 + sdx, y1 + sdy, kShadow);
        g.line(x0, y0, x1, y1, c);
    };

    if (overhead) {
        const int rOuter = 16;
        const uint16_t ringCol = locked ? kGreen : kSilver;
        g.circle(cx, cy + 1, rOuter, kShadow);
        const int tIn = rOuter - 3, tOut = rOuter + 4;
        g.line(cx - tOut, cy + 1, cx - tIn, cy + 1, kShadow);
        g.line(cx + tIn, cy + 1, cx + tOut, cy + 1, kShadow);
        g.line(cx + 1, cy - tOut, cx + 1, cy - tIn, kShadow);
        g.line(cx + 1, cy + tIn, cx + 1, cy + tOut, kShadow);

        g.circle(cx, cy, rOuter, ringCol);
        g.line(cx - tOut, cy, cx - tIn, cy, ringCol);
        g.line(cx + tIn, cy, cx + tOut, cy, ringCol);
        g.line(cx, cy - tOut, cx, cy - tIn, ringCol);
        g.line(cx, cy + tIn, cx, cy + tOut, ringCol);

        if (!locked) {
            g.line(cx - 3, cy + 1, cx + 3, cy + 1, kShadow);
            g.line(cx + 1, cy - 3, cx + 1, cy + 3, kShadow);
            g.line(cx - 3, cy, cx + 3, cy, kSilver);
            g.line(cx, cy - 3, cx, cy + 3, kSilver);
        }

        float sdx = fx, sdy = fy;
        const float maxR = static_cast<float>(rOuter - 2);
        const float dist = sqrtf(sdx * sdx + sdy * sdy);
        if (dist > maxR && dist > 1e-4f) { sdx *= maxR / dist; sdy *= maxR / dist; }
        const int tx = locked ? cx : cx + static_cast<int>(lroundf(sdx));
        const int ty = locked ? cy : cy + static_cast<int>(lroundf(sdy));
        const uint16_t retCol = locked ? kGreen : kAmber;
        g.circle(tx, ty + 1, 5, kShadow);
        if (locked) {
            g.circle(tx, ty, 5, retCol);
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx) g.put(cx + dx, cy + dy, kGreen);
            g.put(cx - 2, cy, kGreen); g.put(cx + 2, cy, kGreen);
            g.put(cx, cy - 2, kGreen); g.put(cx, cy + 2, kGreen);
        } else {
            g.line(tx - 7, ty + 1, tx - 4, ty + 1, kShadow);
            g.line(tx + 4, ty + 1, tx + 7, ty + 1, kShadow);
            g.line(tx + 1, ty - 7, tx + 1, ty - 4, kShadow);
            g.line(tx + 1, ty + 4, tx + 1, ty + 7, kShadow);
            g.put(tx, ty + 1, kShadow);

            g.circle(tx, ty, 5, retCol);
            g.line(tx - 7, ty, tx - 4, ty, retCol);
            g.line(tx + 4, ty, tx + 7, ty, retCol);
            g.line(tx, ty - 7, tx, ty - 4, retCol);
            g.line(tx, ty + 4, tx, ty + 7, retCol);
            g.put(tx, ty, retCol);
        }
    } else if (pdir != 0) {
        // Scheme E (Portrait) — open-center vertical split horizon (auto-rotated +-90 deg)
        const int rRef = 37, rOut = 34, rIn = 12;
        const uint16_t lineCol = locked ? kGreen : kPaper;
        for (int side : {-1, 1}) {
            const int ry = cy + side * rRef;
            g.line(cx - 3, ry + 1, cx + 3, ry + 1, kShadow);
            g.line(cx + 1, ry - 2, cx + 1, ry + 2, kShadow);
            g.line(cx - 3, ry, cx + 3, ry, lineCol);
            g.line(cx, ry - 2, cx, ry + 2, lineCol);
        }
        if (locked) {
            const int upDx = (pdir > 0) ? -1 : 1;
            const int sx0 = min(cx, cx + upDx * 2);
            const int sx1 = max(cx, cx + upDx * 2);
            g.line(cx + 1, cy - rOut, cx + 1, cy - rIn, kShadow);
            g.line(cx + 1, cy + rIn, cx + 1, cy + rOut, kShadow);
            g.line(sx0, cy - rIn + 1, sx1, cy - rIn + 1, kShadow);
            g.line(sx0, cy + rIn + 1, sx1, cy + rIn + 1, kShadow);

            g.line(cx, cy - rOut, cx, cy - rIn, kGreen);
            g.line(cx, cy + rIn, cx, cy + rOut, kGreen);
            g.line(sx0, cy - rIn, sx1, cy - rIn, kGreen);
            g.line(sx0, cy + rIn, sx1, cy + rIn, kGreen);
        } else {
            const float rollC = constrain(roll, -60.0f, 60.0f);
            const float rad = rollC * vflevel::Fusion::kDegToRad;
            const float ca = cosf(rad), sa = sinf(rad);
            const float pdx = constrain(pitch * 0.85f, -20.0f, 20.0f) * (pdir > 0 ? 1.0f : -1.0f);
            const int tx0 = cx + static_cast<int>(lroundf(pdx - rOut * sa));
            const int ty0 = cy + static_cast<int>(lroundf(-rOut * ca));
            const int tx1 = cx + static_cast<int>(lroundf(pdx - rIn * sa));
            const int ty1 = cy + static_cast<int>(lroundf(-rIn * ca));
            const int bx0 = cx + static_cast<int>(lroundf(pdx + rIn * sa));
            const int by0 = cy + static_cast<int>(lroundf(rIn * ca));
            const int bx1 = cx + static_cast<int>(lroundf(pdx + rOut * sa));
            const int by1 = cy + static_cast<int>(lroundf(rOut * ca));
            shadowLine(tx0, ty0, tx1, ty1, kPaper, 1, 0);
            shadowLine(bx0, by0, bx1, by1, kPaper, 1, 0);
        }
    } else {
        // Scheme E (Landscape) — open-center wide split horizon
        const int rRef = 37, rOut = 34, rIn = 12;
        const uint16_t lineCol = locked ? kGreen : kPaper;
        for (int side : {-1, 1}) {
            const int bx = cx + side * rRef;
            g.line(bx - 2, cy + 1, bx + 2, cy + 1, kShadow);
            g.line(bx + 1, cy - 3, bx + 1, cy + 3, kShadow);
            g.line(bx - 2, cy, bx + 2, cy, lineCol);
            g.line(bx, cy - 3, bx, cy + 3, lineCol);
        }
        if (locked) {
            g.line(cx - rOut, cy + 1, cx - rIn, cy + 1, kShadow);
            g.line(cx + rIn, cy + 1, cx + rOut, cy + 1, kShadow);
            g.line(cx - rIn + 1, cy - 2, cx - rIn + 1, cy - 1, kShadow);
            g.line(cx + rIn + 1, cy - 2, cx + rIn + 1, cy - 1, kShadow);

            g.line(cx - rOut, cy, cx - rIn, cy, kGreen);
            g.line(cx + rIn, cy, cx + rOut, cy, kGreen);
            g.line(cx - rIn, cy - 2, cx - rIn, cy, kGreen);
            g.line(cx + rIn, cy - 2, cx + rIn, cy, kGreen);
        } else {
            const float rollC = constrain(roll, -60.0f, 60.0f);
            const float rad = -rollC * vflevel::Fusion::kDegToRad;
            const float ca = cosf(rad), sa = sinf(rad);
            const float pdy = constrain(pitch * 0.85f, -20.0f, 20.0f);
            const int lx0 = cx + static_cast<int>(lroundf(-rOut * ca));
            const int ly0 = cy + static_cast<int>(lroundf(pdy - rOut * sa));
            const int lx1 = cx + static_cast<int>(lroundf(-rIn * ca));
            const int ly1 = cy + static_cast<int>(lroundf(pdy - rIn * sa));
            const int rx0 = cx + static_cast<int>(lroundf(rIn * ca));
            const int ry0 = cy + static_cast<int>(lroundf(pdy + rIn * sa));
            const int rx1 = cx + static_cast<int>(lroundf(rOut * ca));
            const int ry1 = cy + static_cast<int>(lroundf(pdy + rOut * sa));
            shadowLine(lx0, ly0, lx1, ly1, kPaper, 0, 1);
            shadowLine(rx0, ry0, rx1, ry1, kPaper, 0, 1);
        }
    }

    char pill[24];
    uint16_t txtCol = kAmber, border = kGunmetal;
    if (locked) {
        snprintf(pill, sizeof(pill), "LVL 0.0");
        txtCol = kGreen;
        border = kGreen;
    } else if (overhead) {
        snprintf(pill, sizeof(pill), "X%+d Y%+d",
                 static_cast<int>(lroundf(fx)), static_cast<int>(lroundf(fy)));
    } else {
        snprintf(pill, sizeof(pill), "R%+d P%+d",
                 static_cast<int>(lroundf(roll)), static_cast<int>(lroundf(pitch)));
    }
    constexpr int kScale = 2;
    const int tw = Font::textWidth(pill, kScale) + 10;
    const int th = 5 * kScale + 6;
    const int px = Canvas<true>::CW - 4 - tw, py = Canvas<true>::CH - 4 - th;
    if (noticeEnd && noticeEnd + 4 > px) return;
    g.fillRect(px, py, tw, th, kPanel);
    g.frame(px, py, tw, th, border);
    g.text(px + 5, py + 3, pill, txtCol, kScale);
}

int drawOsd(Canvas<true> &g, const vfhud::Metadata &hud) {
    constexpr uint16_t kPaper = Canvas<true>::rgb(235, 235, 225);
    constexpr uint16_t kAmber = Canvas<true>::rgb(255, 170, 40);
    constexpr uint16_t kRed = Canvas<true>::rgb(255, 70, 60);
    constexpr uint16_t kPanel = Canvas<true>::rgb(18, 20, 24);

    drawBatteryBadge(g);

    if (hud.battery >= 0) {
        char warning[12];
        snprintf(warning, sizeof(warning), "CPZ %d%%", hud.battery);
        const int x = Canvas<true>::CW - 6 - Font::textWidth(warning, 2);
        g.fillRect(x - 3, 2, Canvas<true>::CW - x, 14, kPanel);
        g.text(x, 4, warning, kRed, 2);
    }

    const int tk = toastKind.load();
    if (tk != 0 && static_cast<int32_t>(millis() - toastUntil.load()) < 0) {
        const char *msg = tk == 2 ? "BUSY" : "SHOT ERR";
        const uint16_t tc = tk == 2 ? kAmber : kRed;
        constexpr int sc = 2;
        const int tw = Font::textWidth(msg, sc) + 10;
        const int th = 5 * sc + 6;
        const int x = (Canvas<true>::CW - tw) / 2, y = 90;
        g.fillRect(x, y, tw, th, kPanel);
        g.frame(x, y, tw, th, tc);
        g.text(x + 5, y + 3, msg, tc, sc);
    }

    if (!hud.notice[0]) return 0;
    const int width = Font::textWidth(hud.notice, 2) + 10;
    constexpr int y = Canvas<true>::CH - 20;
    g.fillRect(4, y, width, 16, kPanel);
    g.fillRect(4, y, 2, 16, kAmber);
    g.text(10, y + 3, hud.notice, kPaper, 2);
    return 4 + width;
}

void dimFrame(uint16_t *p) {
    for (int i = 0; i < W * H; ++i) {
        const uint16_t v = p[i];
        const uint16_t r = (v >> 11) & 0x1F, gg = (v >> 5) & 0x3F, b = v & 0x1F;
        p[i] = static_cast<uint16_t>((((r * 5) >> 4) << 11) | (((gg * 5) >> 4) << 5) | ((b * 5) >> 4));
    }
}

void drawSaving(Canvas<true> &g, uint32_t now) {
    constexpr uint16_t kShadow = Canvas<true>::rgb(12, 14, 18);
    constexpr uint16_t kPaper = Canvas<true>::rgb(235, 235, 225);
    constexpr uint16_t kGreen = Canvas<true>::rgb(60, 230, 110);
    constexpr uint16_t kPanel = Canvas<true>::rgb(18, 20, 24);
    char msg[16];
    static const char *dots = "...";
    snprintf(msg, sizeof(msg), "SAVING%.*s", static_cast<int>((now / 250) % 4), dots);
    constexpr int sc = 2;
    const int tw = Font::textWidth(msg, sc) + 14;
    const int th = 5 * sc + 8;
    const int x = (Canvas<true>::CW - tw) / 2, y = (Canvas<true>::CH - th) / 2;
    g.fillRect(x + 1, y + 1, tw, th, kShadow);
    g.fillRect(x, y, tw, th, kPanel);
    g.frame(x, y, tw, th, kGreen);
    g.text(x + 7, y + 4, msg, kPaper, sc);
}

// -------- Direct mDNS discovery (unicast straight to 10.77.53.1) --------
bool discoverDirect(vfproto::Endpoint &out) {
    if (WiFi.status() != WL_CONNECTED) return false;
    return vfproto::discover(out, inet_addr(vfnet::camera), [] {
        delay(10);
        return !stopping && !netReconfig && !pairingMode && WiFi.status() == WL_CONNECTED;
    });
}

// -------- Shutter request task (Core 0) --------
int postShoot(const vfproto::Endpoint &target) {
    IPAddress ip;
    if (WiFi.status() != WL_CONNECTED || !ip.fromString(target.host)) return 0;
    WiFiClient c;
    if (!c.connect(ip, target.port, 900) || stopping) return 0;
    c.setTimeout(2);
    c.setNoDelay(true);
    char req[320];
    const int n = snprintf(req, sizeof(req),
        "POST /shoot?key=%s HTTP/1.1\r\nHost: %s:%u\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
        target.key, target.host, target.port);
    if (n <= 0 || n >= static_cast<int>(sizeof(req))) { c.stop(); return 0; }
    if (send(c.fd(), req, n, MSG_DONTWAIT) != n) { c.stop(); return 0; }
    char line[96];
    size_t used = 0;
    bool got = false;
    const uint32_t t0 = millis();
    while (!stopping && millis() - t0 < 1500 && !got) {
        while (!stopping && millis() - t0 < 1500 && c.available()) {
            const int ch = c.read();
            if (ch < 0) break;
            if (ch == '\n') { got = true; break; }
            if (ch != '\r' && used + 1 < sizeof(line)) line[used++] = static_cast<char>(ch);
        }
        if (!got && !c.connected()) break;
        if (!got) delay(2);
    }
    line[used] = 0;
    const int code = !got ? 0 : strstr(line, " 200 ") ? 200 : strstr(line, " 409 ") ? 409 : 0;
    c.stop();
    return code;
}

void shutterTask(void *) {
    while (!stopping) {
        if (!shotPending.exchange(false)) { delay(15); continue; }
        vfproto::Endpoint target;
        {
            std::lock_guard<std::mutex> guard(configMutex);
            target = pendingShot;
            pendingShot = {};
        }
        const int code = stopping ? 0 : postShoot(target);
        Serial.printf("[VF] shoot %s\n", code == 200 ? "ok" : code == 409 ? "busy" : "failed");
        if (code != 200) {
            toastKind = code == 409 ? 2 : 1;
            toastUntil = millis() + (code == 409 ? 1200 : 1500);
        }
        shotInFlight = false;
    }
    shutterDone = true;
    vTaskDelete(nullptr);
}

void triggerShutter() {
    if (stopping || !enabled || pairingMode || shotInFlight.exchange(true)) return;
    std::lock_guard<std::mutex> guard(configMutex);
    if (savingActive || shutterDone || !connected.port) {
        shotInFlight = false;
        toastKind = savingActive ? 2 : 1;
        toastUntil = millis() + 1000;
        return;
    }
    pendingShot = connected;
    blackoutUntil = millis() + 280;
    shotPending = true;
}

// -------- MJPEG decoder (ESP32-S3 ROM TJpgDec) --------
void stats() {
    const auto now = millis();
    if (now - lastStatsMs < 10000) return;
    Serial.printf("[VF] fps=%.2f decode_ms=%.2f display_ms=%.2f heap=%u psram=%u stack=%u rssi=%d bat=%d%%(%dmV) lvl=%d clean=%d pair=%d\n",
                  framesCount * 1000.0 / (now - lastStatsMs),
                  decodeUs / (1000.0 * max(1u, framesCount)),
                  displayUs / (1000.0 * max(1u, framesCount)),
                  ESP.getFreeHeap(), ESP.getFreePsram(),
                  static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)),
                  WiFi.RSSI(), batteryPct.load(), batteryMv.load(),
                  static_cast<int>(levelOn.load()), static_cast<int>(cleanView.load()),
                  static_cast<int>(pairingMode.load()));
    lastStatsMs = now;
    framesCount = decodeUs = displayUs = 0;
}

void workerMessage(uint16_t *screenBuf, const char *title, const char *subtitle = nullptr,
                   const char *footer = nullptr) {
    syncBrightness();
    if (screenBuf) {
        renderStatusInto(screenBuf, title, subtitle, -1, footer);
        M5.Display.waitDMA();
        M5.Display.pushImage(0, 0, W, H, screenBuf);
    } else {
        M5.Display.fillScreen(TFT_BLACK);
        M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
        M5.Display.drawCenterString(title, W / 2, 113);
    }
    Serial.printf("[VF] %s\n", title);
}

struct Decoder {
    uint8_t *jpeg;
    uint16_t *screen;
    size_t size, pos;
    int16_t row[320], col[170];
    bool portrait;
    uint8_t *pool;

    static uint32_t input(esp_rom_tjpgd_dec_t *jd, uint8_t *out, uint32_t n) {
        auto &d = *static_cast<Decoder *>(jd->device);
        n = min(n, static_cast<uint32_t>(d.size - d.pos));
        if (out) memcpy(out, d.jpeg + d.pos, n);
        d.pos += n;
        return n;
    }

    static uint32_t output(esp_rom_tjpgd_dec_t *jd, void *pixels, esp_rom_tjpgd_rect_t *r) {
        auto &d = *static_cast<Decoder *>(jd->device);
        auto *p = static_cast<uint8_t *>(pixels);
        for (unsigned y = r->top; y <= r->bottom; ++y) {
            const int col = d.portrait ? 0 : d.col[y];
            for (unsigned x = r->left; x <= r->right; ++x, p += 3) {
                const int offset = d.portrait ? static_cast<int>(y * W + x) : d.row[x] * W + col;
                if (d.portrait || (d.row[x] >= 0 && col >= 0))
                    d.screen[offset] = static_cast<uint16_t>(((p[0] & 248) << 8) | ((p[1] & 252) << 3) | (p[2] >> 3));
            }
        }
        return !stopping;
    }

    bool draw(size_t bytes, uint16_t *dst) {
        size = bytes;
        pos = 0;
        screen = dst;
        esp_rom_tjpgd_dec_t jd{};
        const auto prep = esp_rom_tjpgd_prepare(&jd, input, pool, 8192, this);
        if (prep != JDR_OK) {
            Serial.printf("[VF] jd_prepare=%d bytes=%u\n", static_cast<int>(prep), static_cast<unsigned>(bytes));
            return false;
        }
        portrait = jd.width == W && jd.height == H;
        if (portrait) {
            const auto r = esp_rom_tjpgd_decomp(&jd, output, 0);
            if (r != JDR_OK) Serial.printf("[VF] jd_decomp=%d bytes=%u\n", static_cast<int>(r), static_cast<unsigned>(bytes));
            return r == JDR_OK;
        }
        if ((jd.width != 226 && jd.width != 320) || jd.height != 170) {
            Serial.printf("[VF] jd_size=%dx%d\n", static_cast<int>(jd.width), static_cast<int>(jd.height));
            return false;
        }
        const float scale = min(static_cast<float>(H) / jd.width, static_cast<float>(W) / jd.height);
        const int h = lroundf(jd.width * scale), w = lroundf(jd.height * scale);
        memset(row, -1, sizeof(row));
        memset(col, -1, sizeof(col));
        for (int i = 0; i < h; ++i)
            row[(2 * i + 1) * jd.width / (2 * h)] = (H - h) / 2 + (VF_ROTATE == 90 ? i : h - 1 - i);
        for (int i = 0; i < w; ++i)
            col[(2 * i + 1) * jd.height / (2 * w)] = (W - w) / 2 + (VF_ROTATE == 90 ? w - 1 - i : i);
        memset(dst, 0, W * H * 2);
        return esp_rom_tjpgd_decomp(&jd, output, 0) == JDR_OK;
    }
};

struct Reader {
    int fd = -1;
    uint8_t data[1460];
    int at = 0, end = 0;
    uint32_t since = 0;
    vfhud::Metadata hud;
    bool boundaryRead = false;
    bool saving = false;

    bool read(uint8_t *dst, size_t n) {
        while (n && !stopping && !netReconfig && !pairingMode && millis() - since < 4000) {
            if (at == end) {
                const auto start = millis();
                do {
                    end = recv(fd, data, sizeof(data), MSG_DONTWAIT);
                    if (end > 0) break;
                    if (!end || (errno != EAGAIN && errno != EWOULDBLOCK) ||
                        stopping || netReconfig || pairingMode || millis() - start > 1600) {
                        return false;
                    }
                    delay(2);
                } while (true);
                at = 0;
            }
            const size_t count = min(n, static_cast<size_t>(end - at));
            memcpy(dst, data + at, count);
            dst += count;
            n -= count;
            at += count;
        }
        return n == 0;
    }

    bool line(char *text, size_t limit) {
        size_t n = 0;
        while (n + 1 < limit) {
            uint8_t c;
            if (!read(&c, 1)) return false;
            if (c == '\n') { text[n] = 0; return true; }
            if (c != '\r') text[n++] = static_cast<char>(c);
        }
        return false;
    }

    size_t part(uint8_t *dst) {
        since = millis();
        char buf[256];
        if (!boundaryRead) {
            do { if (!line(buf, sizeof(buf))) return 0; } while (!buf[0]);
            if (strcmp(buf, "--frame")) return 0;
        }
        boundaryRead = false;
        size_t len = 0;
        saving = false;
        hud = {};
        for (;;) {
            if (!line(buf, sizeof(buf))) return 0;
            if (!buf[0]) break;
            hud.parse(buf);
            if (!strcasecmp(buf, "X-FilmBox-State: saving")) saving = true;
            if (!strncasecmp(buf, "Content-Length:", 15)) {
                char *tail;
                len = strtoul(buf + 15, &tail, 10);
                if (*tail || !len || len > kMaxJpeg) return 0;
            }
        }
        if (len) return read(dst, len) ? len : 0;
        const char sep[] = "\r\n--frame\r\n";
        while (len < kMaxJpeg && read(dst + len, 1)) {
            ++len;
            if (dst[len - 1] == '\n' && len >= sizeof(sep) - 1 &&
                !memcmp(dst + len - (sizeof(sep) - 1), sep, sizeof(sep) - 1)) {
                boundaryRead = true;
                return len - (sizeof(sep) - 1);
            }
        }
        return 0;
    }
};

bool receive(Decoder &decoder, uint16_t *screens, const vfproto::Endpoint &target) {
    IPAddress ip;
    WiFiClient client;
    if (!ip.fromString(target.host) || !client.connect(ip, target.port, 900) || stopping || netReconfig || pairingMode)
        return false;
    client.setTimeout(1);
    client.setNoDelay(true);
    char buf[320];
    int n = snprintf(buf, sizeof(buf),
        "GET /live.mjpg?key=%s&fps=%u&q=48&fit=135x240&rot=%d HTTP/1.1\r\nHost: %s:%u\r\nConnection: close\r\n\r\n",
        target.key, static_cast<unsigned>(targetFps.load()), VF_ROTATE, target.host, target.port);
    if (n <= 0 || n >= static_cast<int>(sizeof(buf)) || send(client.fd(), buf, n, MSG_DONTWAIT) != n)
        return false;

    Reader reader;
    reader.fd = client.fd();
    reader.since = millis();
    if (!reader.line(buf, sizeof(buf))) return false;
    if (!strstr(buf, " 200 ")) return false;
    do { if (!reader.line(buf, sizeof(buf))) return false; } while (buf[0]);

    desiredBright = userBright.load();
    syncBrightness();

    M5.Display.startWrite();
    unsigned index = 0;
    char lastNotice[27] = {};
    while (!stopping && !netReconfig && !pairingMode) {
        const size_t bytes = reader.part(decoder.jpeg);
        if (!bytes) { Serial.println("[VF] part timeout"); break; }
        const uint32_t now = millis();
        lastFrameMs = now;
        savingActive = reader.saving;

        auto *dst = screens + (index & 1) * W * H;
        const auto startUs = micros();
        if (!decoder.draw(bytes, dst)) break;
        if (!index) {
            std::lock_guard<std::mutex> guard(configMutex);
            connected = target;
        }
        const auto decodedUs = micros();
        const bool black = static_cast<int32_t>(now - blackoutUntil.load()) < 0;
        const bool saving = !black && savingActive.load();
        const bool clean = cleanView.load();
        if (black) {
            memset(dst, 0, W * H * 2);
        } else if (!clean) {
            if (saving) dimFrame(dst);
            Canvas<true> g{dst};
            const int noticeEnd = drawOsd(g, reader.hud);
            drawLevel(g, noticeEnd);
            if (saving) drawSaving(g, now);
        }
        const char *visible = (clean || black) ? "" : reader.hud.notice;
        if (strcmp(lastNotice, visible)) {
            snprintf(lastNotice, sizeof(lastNotice), "%s", visible);
            Serial.printf("[VF] notice=%s\n", lastNotice);
        }

        M5.Display.waitDMA();
        syncBrightness();
        M5.Display.pushImageDMA(0, 0, W, H, dst);
        decodeUs += decodedUs - startUs;
        displayUs += micros() - decodedUs;
        if (index < 3) Serial.printf("[VF] frame %u: %u bytes\n", index, static_cast<unsigned>(bytes));
        ++index;
        ++framesCount;
        stats();
        delay(1);
    }
    M5.Display.waitDMA();
    M5.Display.endWrite();
    {
        std::lock_guard<std::mutex> guard(configMutex);
        connected = {};
    }
    savingActive = false;
    return index > 0;
}

// -------- Scheme A Wireless Pairing (X25519 + 4-digit SAS confirmation on CPZ) --------
bool extractKv(const char *body, const char *key, char *out, size_t outSize) {
    const size_t klen = strlen(key);
    const char *p = body;
    while (p && *p) {
        if (!strncmp(p, key, klen) && p[klen] == '=') {
            const char *v = p + klen + 1;
            const char *end = v;
            while (*end && *end != '&' && *end != '\r' && *end != '\n') ++end;
            const size_t n = static_cast<size_t>(end - v);
            if (n == 0 || n >= outSize) return false;
            memcpy(out, v, n);
            out[n] = '\0';
            return true;
        }
        p = strchr(p, '&');
        if (p) ++p;
    }
    return false;
}

int pairHttpRequest(const char *method, const char *path, char *bodyOut, size_t bodySize) {
    IPAddress ip;
    if (!ip.fromString(fbpair::kPairCameraIp)) return 0;
    WiFiClient c;
    if (!c.connect(ip, kFilmBoxPort, 1200) || stopping || pairCancelReq) return 0;
    c.setTimeout(2);
    c.setNoDelay(true);
    char req[256];
    const int n = snprintf(req, sizeof(req),
        "%s %s HTTP/1.1\r\nHost: %s:%u\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
        method, path, fbpair::kPairCameraIp, static_cast<unsigned>(kFilmBoxPort));
    if (n <= 0 || n >= static_cast<int>(sizeof(req))) { c.stop(); return 0; }
    if (send(c.fd(), req, n, MSG_DONTWAIT) != n) { c.stop(); return 0; }

    char resp[512];
    size_t used = 0;
    const uint32_t t0 = millis();
    while (!stopping && !pairCancelReq && millis() - t0 < 2000 && used + 1 < sizeof(resp)) {
        while (c.available() && used + 1 < sizeof(resp)) {
            const int ch = c.read();
            if (ch < 0) break;
            resp[used++] = static_cast<char>(ch);
        }
        if (!c.connected() && !c.available()) break;
        delay(4);
    }
    resp[used] = '\0';
    c.stop();

    int code = 0;
    if (strncmp(resp, "HTTP/1.", 7) == 0) {
        const char *sp = strchr(resp, ' ');
        if (sp) code = atoi(sp + 1);
    }
    if (bodyOut && bodySize > 0) {
        bodyOut[0] = '\0';
        const char *sep = strstr(resp, "\r\n\r\n");
        if (sep) {
            sep += 4;
            snprintf(bodyOut, bodySize, "%s", sep);
        }
    }
    return code;
}

void joinDirectAp(const vfnet::Pair &pair) {
    WiFi.disconnect(false, false);
    delay(60);
    Serial.printf("[VF] joining camera AP %s\n", pair.ssid);
    if (WiFi.config(IPAddress(10, 77, 53, 2), IPAddress(10, 77, 53, 1), IPAddress(255, 255, 255, 0))) {
        WiFi.begin(pair.ssid, pair.psk, vfnet::channel);
    }
}

bool saveDirectPairToNvs(const char *rawPair, const vfnet::Pair &parsed) {
    Preferences prefs;
    const bool ok = prefs.begin("net_cfg", false) &&
                    prefs.putString("fb_direct", rawPair) == strlen(rawPair);
    prefs.end();
    if (ok) {
        std::lock_guard<std::mutex> guard(configMutex);
        directPair = parsed;
        hasDirect = true;
    }
    return ok;
}

bool runPairingStep(uint16_t *screens) {
    const char *footer = hasDirect.load() ? "K1: CANCEL PAIRING" : "CPZ: PRESS W THEN P";
    workerMessage(screens, "PAIRING...", "ON CAMERA: W -> P", footer);

    // 1. Scan channel 6 for any FilmBox-PAIR-XXXX AP (pick strongest RSSI)
    WiFi.disconnect(false, false);
    delay(60);
    String bestSsid;
    int bestRssi = -1000;
    while (!stopping && pairingMode && !pairCancelReq && !netReconfig) {
        syncBrightness();
        const int n = WiFi.scanNetworks(false, false, false, 200, fbpair::kDirectChannel);
        bestSsid = "";
        bestRssi = -1000;
        for (int i = 0; i < n; ++i) {
            const String s = WiFi.SSID(i);
            const auto enc = WiFi.encryptionType(i);
            const bool wpa2 = (enc == WIFI_AUTH_WPA2_PSK ||
                               enc == WIFI_AUTH_WPA_WPA2_PSK ||
                               enc == WIFI_AUTH_WPA2_WPA3_PSK);
            if (s.startsWith(fbpair::kPairApPrefix) && s.length() == 17 && wpa2 && WiFi.RSSI(i) > bestRssi) {
                bestSsid = s;
                bestRssi = WiFi.RSSI(i);
            }
        }
        WiFi.scanDelete();
        if (bestSsid.length() == 17) break;
        for (int i = 0; i < 15 && !stopping && pairingMode && !pairCancelReq && !netReconfig; ++i) delay(25);
    }
    if (stopping || !pairingMode || pairCancelReq || netReconfig || bestSsid.length() != 17) return false;

    // 2. Associate with FilmBox-PAIR-XXXX using static 10.77.54.2
    Serial.printf("[VF] pairing AP found: %s (rssi=%d)\n", bestSsid.c_str(), bestRssi);
    workerMessage(screens, "PAIRING...", bestSsid.c_str(), footer);
    if (!WiFi.config(IPAddress(10, 77, 54, 2), IPAddress(10, 77, 54, 1), IPAddress(255, 255, 255, 0))) return false;
    WiFi.begin(bestSsid.c_str(), fbpair::kPairApPsk, fbpair::kDirectChannel);
    const uint32_t joinStart = millis();
    while (!stopping && pairingMode && !pairCancelReq && WiFi.status() != WL_CONNECTED && millis() - joinStart < 6000) {
        delay(40);
    }
    if (WiFi.status() != WL_CONNECTED) return false;
    WiFi.setSleep(false);

    // 3. Ephemeral X25519 key agreement with FilmBox /pair/start
    uint8_t privS3[32]{}, pubS3[32]{};
    esp_fill_random(privS3, sizeof(privS3));
    fbpair::x25519_public(pubS3, privS3);
    char pubHex[65]{};
    fbpair::to_hex(pubS3, 32, pubHex);

    char startPath[112];
    snprintf(startPath, sizeof(startPath), "/pair/start?pub=%s", pubHex);
    char body[256]{};
    int code = 0;
    for (int attempt = 0; attempt < 5 && !stopping && pairingMode && !pairCancelReq; ++attempt) {
        code = pairHttpRequest("POST", startPath, body, sizeof(body));
        if (code == 200) break;
        delay(250);
    }
    if (code != 200) {
        memset(privS3, 0, sizeof(privS3));
        Serial.printf("[VF] pair/start failed code=%d\n", code);
        return false;
    }

    char sid[24]{}, pubCpzHex[68]{}, nonceHex[36]{};
    uint8_t pubCpz[32]{}, nonce[16]{}, shared[32]{};
    if (!extractKv(body, "id", sid, sizeof(sid)) ||
        !extractKv(body, "pub", pubCpzHex, sizeof(pubCpzHex)) ||
        !extractKv(body, "nonce", nonceHex, sizeof(nonceHex)) ||
        !fbpair::from_hex(pubCpzHex, strlen(pubCpzHex), pubCpz, 32) ||
        !fbpair::from_hex(nonceHex, strlen(nonceHex), nonce, 16)) {
        memset(privS3, 0, sizeof(privS3));
        return false;
    }
    fbpair::x25519(shared, privS3, pubCpz);
    memset(privS3, 0, sizeof(privS3));
    if (fbpair::is_all_zero32(shared)) return false;

    const uint32_t sas = fbpair::sas_code(shared, pubS3, pubCpz);
    Serial.printf("[VF] pair code=%04u ap=%s\n", static_cast<unsigned>(sas), bestSsid.c_str());
    syncBrightness();
    renderPairCodeInto(screens, sas, bestSsid.c_str());
    M5.Display.waitDMA();
    M5.Display.pushImage(0, 0, W, H, screens);

    // 4. Poll /pair/poll until user presses ENTER on CPZ
    char pollPath[64];
    snprintf(pollPath, sizeof(pollPath), "/pair/poll?id=%s", sid);
    const uint32_t pollStart = millis();
    bool ok = false;
    while (!stopping && pairingMode && !pairCancelReq && WiFi.status() == WL_CONNECTED && millis() - pollStart < 60000) {
        body[0] = '\0';
        const int pcode = pairHttpRequest("GET", pollPath, body, sizeof(body));
        if (pcode == 200) {
            char ctHex[140]{}, macHex[68]{};
            uint8_t ct[64]{}, mac[32]{}, pt[65]{};
            if (extractKv(body, "ct", ctHex, sizeof(ctHex)) &&
                extractKv(body, "mac", macHex, sizeof(macHex))) {
                const size_t ctLen = strlen(ctHex) / 2;
                if (ctLen >= 48 && ctLen <= 64 &&
                    fbpair::from_hex(ctHex, strlen(ctHex), ct, ctLen) &&
                    fbpair::from_hex(macHex, strlen(macHex), mac, 32) &&
                    fbpair::decrypt_payload(shared, nonce, ct, ctLen, mac, pt)) {
                    pt[ctLen] = '\0';
                    vfnet::Pair parsed;
                    if (parsed.parse(reinterpret_cast<const char *>(pt)) &&
                        saveDirectPairToNvs(reinterpret_cast<const char *>(pt), parsed)) {
                        Serial.printf("[VF] paired ssid=%s\n", parsed.ssid);
                        workerMessage(screens, "PAIRED!", parsed.ssid, "CONNECTING TO LIVE...");
                        ok = true;
                    }
                    memset(pt, 0, sizeof(pt));
                }
            }
            break;
        }
        if (pcode == 410 || pcode == 403) {
            Serial.printf("[VF] pair rejected code=%d\n", pcode);
            break;
        }
        for (int i = 0; i < 12 && !stopping && pairingMode && !pairCancelReq; ++i) delay(30);
    }

    memset(shared, 0, sizeof(shared));
    WiFi.disconnect(false, false);
    if (ok) {
        delay(900);
        pairingMode = false;
        netReconfig = true;
    }
    return ok;
}

void worker(void *) {
    Decoder d{};
    d.jpeg = static_cast<uint8_t *>(ps_malloc(kMaxJpeg));
    d.pool = static_cast<uint8_t *>(malloc(8192));
    auto *screens = static_cast<uint16_t *>(ps_malloc(W * H * 2 * sizeof(uint16_t)));
    lastStatsMs = millis();
    framesCount = decodeUs = displayUs = 0;
    const bool allocated = d.jpeg && d.pool && screens;

    enum class ScreenState { None, Connecting, NoSignal };
    ScreenState shown = ScreenState::None;
    uint32_t lastJoinAttempt = 0;
    uint32_t lastRedrawBat = 0;

    auto showOnce = [&](ScreenState st, const char *title, const char *sub = nullptr) {
        if (shown == st) return;
        shown = st;
        lastRedrawBat = millis();
        workerMessage(screens, title, sub);
    };

    if (!allocated) {
        workerMessage(nullptr, "LOW MEMORY");
    }

    while (!stopping) {
        if (!allocated) {
            delay(50);
            continue;
        }

        // Wireless Pairing Mode (unpaired boot, boot-hold KEY2, KEY1+KEY2 hold, or VF PAIR)
        if (!hasDirect.load()) pairingMode = true;
        if (pairingMode.load()) {
            shown = ScreenState::None;
            pairCancelReq = false;
            netReconfig = false;
            runPairingStep(screens);
            if (pairCancelReq.exchange(false) && hasDirect.load()) {
                pairingMode = false;
                netReconfig = true;
                Serial.println("[VF] pairing cancelled -> returning to paired camera");
            }
            continue;
        }

        vfnet::Pair pairCopy;
        {
            std::lock_guard<std::mutex> guard(configMutex);
            pairCopy = directPair;
        }
        if (!pairCopy.ssid[0]) {
            pairingMode = true;
            continue;
        }

        if (netReconfig.exchange(false) ||
            (WiFi.status() != WL_CONNECTED && (lastJoinAttempt == 0 || millis() - lastJoinAttempt >= 4500))) {
            showOnce(ScreenState::Connecting, "CONNECTING...", pairCopy.ssid);
            joinDirectAp(pairCopy);
            lastJoinAttempt = millis();
        }

        bool played = false;
        if (WiFi.status() == WL_CONNECTED) {
            vfproto::Endpoint target;
            if (discoverDirect(target) && !stopping && !pairingMode && !netReconfig &&
                target.port && !strcmp(target.host, vfnet::camera)) {
                played = receive(d, screens, target);
            }
            if (played) {
                shown = ScreenState::None;
                lastJoinAttempt = millis();
            }
        }

        if (!stopping && !pairingMode && !netReconfig && !played) {
            const uint32_t now = millis();
            if (shown != ScreenState::NoSignal && shown != ScreenState::Connecting) {
                showOnce(ScreenState::NoSignal, "NO SIGNAL", pairCopy.ssid);
            } else if (shown == ScreenState::Connecting && now - lastJoinAttempt >= 4000) {
                showOnce(ScreenState::NoSignal, "NO SIGNAL", pairCopy.ssid);
            } else if (now - lastRedrawBat >= 5000) {
                const char *title = (shown == ScreenState::Connecting) ? "CONNECTING..." : "NO SIGNAL";
                workerMessage(screens, title, pairCopy.ssid);
                lastRedrawBat = now;
            }
        }

        syncBrightness();
        for (int i = 0; i < 16 && !stopping && !pairingMode && !netReconfig; ++i) delay(20);
        stats();
    }

    M5.Display.waitDMA();
    free(screens);
    free(d.pool);
    free(d.jpeg);
    workerDone = true;
    vTaskDelete(nullptr);
}

// -------- Helpers & NVS persistence --------
void wakeScreen() {
    lastInputMs = millis();
    if (dimmed) {
        dimmed = false;
        desiredBright = userBright.load();
        if (!enabled) syncBrightness();
    }
}

void setClean(bool on) {
    cleanView = on;
    Serial.printf("[VF] clean=%d\n", static_cast<int>(on));
}

void setLevel(bool on) {
    if (on && cleanView.load()) setClean(false);
    if (levelOn.exchange(on) == on) return;
    Preferences prefs;
    if (prefs.begin("net_cfg", false)) {
        prefs.putBool("fb_level", on);
        prefs.end();
    }
    Serial.printf("[VF] level=%s\n", on ? "on" : "off");
}

float currentRawRollErr() { return rollQ.load() / 1000.0f + rollOffsetDeg; }
float currentRawPitchErr() { return pitchQ.load() / 1000.0f + pitchOffsetDeg; }

void readBatteryOnce() {
    const int16_t mv = M5.Power.getBatteryVoltage();
    batteryMv = mv;
    charging = (static_cast<int>(M5.Power.isCharging()) == 1);
    int pct = static_cast<int>(M5.Power.getBatteryLevel());
    if (pct < 0 || pct > 100) pct = constrain((static_cast<int>(mv) - 3300) * 100 / 900, 0, 100);
    batteryPct = pct;
}

// -------- Serial diagnostics & configuration (115200, line-based) --------
void serialCommands() {
    static char line[160];
    static size_t used = 0;
    static bool overflow = false;

    for (int i = 0; i < 160 && Serial.available(); ++i) {
        const int c = Serial.read();
        if (c < 0 || c == '\r') continue;
        if (c != '\n') {
            if (used < sizeof(line) - 1) line[used++] = static_cast<char>(c);
            else overflow = true;
            continue;
        }
        line[used] = 0;
        used = 0;
        if (overflow) { overflow = false; continue; }
        if (!line[0]) continue;
        wakeScreen();

        if (!strcmp(line, "VF STOP") && enabled) {
            stopping = true;
        } else if (!strcmp(line, "VF START") && !enabled) {
            startRequested = true;
        } else if (!strcmp(line, "VF PAIR")) {
            pairingMode = true;
            pairCancelReq = false;
            Serial.println("[VF] pairing started");
        } else if (!strcmp(line, "VF UNPAIR")) {
            Preferences prefs;
            if (prefs.begin("net_cfg", false)) {
                if (prefs.isKey("fb_direct")) prefs.remove("fb_direct");
                prefs.end();
            }
            {
                std::lock_guard<std::mutex> guard(configMutex);
                directPair = {};
            }
            hasDirect = false;
            pairingMode = true;
            pairCancelReq = false;
            netReconfig = true;
            Serial.println("[VF] unpaired -> pairing mode");
        } else if (!strcmp(line, "VF SHOT") && enabled) {
            triggerShutter();
        } else if (!strcmp(line, "VF CLEAN ON")) {
            setClean(true);
        } else if (!strcmp(line, "VF CLEAN OFF")) {
            setClean(false);
        } else if (!strcmp(line, "VF LEVEL ON")) {
            setLevel(true);
        } else if (!strcmp(line, "VF LEVEL OFF")) {
            setLevel(false);
        } else if (!strcmp(line, "VF LEVEL CAL")) {
            if (!(poseFlags.load() & kPoseValid)) {
                Serial.println("[VF] IMU not ready");
            } else {
                rollOffsetDeg = vfproto::offset(currentRawRollErr());
                pitchOffsetDeg = vfproto::offset(currentRawPitchErr());
                Preferences prefs;
                if (prefs.begin("net_cfg", false)) {
                    prefs.putFloat("fb_roll_off", rollOffsetDeg);
                    prefs.putFloat("fb_pitch_off", pitchOffsetDeg);
                    prefs.end();
                }
                fusion.reset();
                setLevel(true);
                Serial.printf("[VF] level cal roll_off=%.1f pitch_off=%.1f\n", rollOffsetDeg, pitchOffsetDeg);
            }
        } else if (!strncmp(line, "VF LEVEL AXES ", 14)) {
            vflevel::AxisMap m;
            if (vflevel::parseAxes(line + 14, m)) {
                axisMap = m;
                Preferences prefs;
                if (prefs.begin("net_cfg", false)) {
                    prefs.putString("vf_axes", line + 14);
                    prefs.end();
                }
                fusion.reset();
                Serial.printf("[VF] axes=%s\n", line + 14);
            } else {
                Serial.println("[VF] invalid axes");
            }
        } else if (!strncmp(line, "VF LEVEL OFFSET ", 16)) {
            float r, p;
            if (sscanf(line + 16, "%f %f", &r, &p) == 2) {
                rollOffsetDeg = constrain(r, -30.0f, 30.0f);
                pitchOffsetDeg = constrain(p, -30.0f, 30.0f);
                Preferences prefs;
                if (prefs.begin("net_cfg", false)) {
                    prefs.putFloat("fb_roll_off", rollOffsetDeg);
                    prefs.putFloat("fb_pitch_off", pitchOffsetDeg);
                    prefs.end();
                }
                fusion.reset();
                Serial.printf("[VF] offsets=%.1f,%.1f\n", rollOffsetDeg, pitchOffsetDeg);
            } else {
                Serial.println("[VF] invalid offset");
            }
        } else if (!strcmp(line, "VF IMU")) {
            const uint8_t fl = poseFlags.load();
            const int pd = portraitDir.load();
            Serial.printf("[VF] imu accel=%.3f,%.3f,%.3f gyro=%.1f,%.1f,%.1f roll=%.1f pitch=%.1f orient=%s flat=%.1f,%.1f valid=%d locked=%d overhead=%d\n",
                          fusion.rawAccel[0], fusion.rawAccel[1], fusion.rawAccel[2],
                          fusion.rawGyro[0], fusion.rawGyro[1], fusion.rawGyro[2],
                          rollQ.load() / 1000.0f, pitchQ.load() / 1000.0f,
                          pd > 0 ? "PORT_CW" : (pd < 0 ? "PORT_CCW" : "LAND"),
                          flatXQ.load() / 1000.0f, flatYQ.load() / 1000.0f,
                          (fl & kPoseValid) ? 1 : 0, (fl & kPoseLocked) ? 1 : 0,
                          (fl & kPoseOverhead) ? 1 : 0);
        } else if (!strcmp(line, "VF STATUS")) {
            vfproto::Endpoint status;
            char pairedSsid[17]{};
            {
                std::lock_guard<std::mutex> guard(configMutex);
                status = connected;
                memcpy(pairedSsid, directPair.ssid, sizeof(pairedSsid));
            }
            Serial.printf("[VF] active=%d paired=%d host=%s:%u fps=%u ip=%s level=%d bat=%d%%(%dmV%s) axes=map%d,%d,%d/%+.0f,%+.0f,%+.0f off=%.1f,%.1f direct=1 configured=%d ssid=%s clean=%d pairing=%d\n",
                          static_cast<int>(enabled.load()), status.port != 0,
                          status.port ? status.host : vfnet::camera, status.port,
                          static_cast<unsigned>(targetFps.load()),
                          WiFi.localIP().toString().c_str(),
                          static_cast<int>(levelOn.load()),
                          batteryPct.load(), batteryMv.load(), charging.load() ? "+" : "",
                          axisMap.idx[0], axisMap.idx[1], axisMap.idx[2],
                          axisMap.sign[0], axisMap.sign[1], axisMap.sign[2],
                          rollOffsetDeg, pitchOffsetDeg,
                          static_cast<int>(pairedSsid[0] != 0),
                          pairedSsid[0] ? pairedSsid : "none",
                          static_cast<int>(cleanView.load()),
                          static_cast<int>(pairingMode.load()));
        } else if (!strncmp(line, "VF DIRECT ", 10)) {
            vfnet::Pair pair{};
            const bool clear = !strcmp(line + 10, "OFF");
            bool ok = clear || pair.parse(line + 10);
            Preferences prefs;
            if (ok && prefs.begin("net_cfg", false)) {
                ok = clear ? (!prefs.isKey("fb_direct") || prefs.remove("fb_direct"))
                           : prefs.putString("fb_direct", line + 10) == strlen(line + 10);
                prefs.end();
            } else {
                ok = false;
            }
            if (ok) {
                {
                    std::lock_guard<std::mutex> guard(configMutex);
                    directPair = pair;
                }
                hasDirect = !clear;
                pairingMode = clear;
                netReconfig = true;
            }
            Serial.println(ok ? "[VF] direct config saved" : "[VF] invalid direct config");
        } else if (!strncmp(line, "VF BRIGHT ", 10)) {
            int b = atoi(line + 10);
            if (b >= 15 && b <= 255) {
                userBright = static_cast<uint8_t>(b);
                desiredBright = b;
                dimmed = false;
                if (!enabled) syncBrightness();
                Preferences prefs;
                if (prefs.begin("net_cfg", false)) {
                    prefs.putUChar("fb_bright", static_cast<uint8_t>(b));
                    prefs.end();
                }
                Serial.printf("[VF] bright=%d\n", b);
            } else {
                Serial.println("[VF] invalid bright (15..255)");
            }
        } else if (!strncmp(line, "VF FPS ", 7)) {
            int f = atoi(line + 7);
            if (f >= 1 && f <= 25) {
                targetFps = static_cast<uint8_t>(f);
                Preferences prefs;
                if (prefs.begin("net_cfg", false)) {
                    prefs.putUChar("fb_fps", static_cast<uint8_t>(f));
                    prefs.end();
                }
                Serial.printf("[VF] fps=%d\n", f);
            } else {
                Serial.println("[VF] invalid fps (1..25)");
            }
        } else if (!strcmp(line, "VF HELP")) {
            Serial.println("[VF] cmds: VF STATUS | VF PAIR | VF UNPAIR | VF STOP | VF START | VF SHOT");
            Serial.println("[VF]       VF DIRECT <ssid> <psk>|OFF | VF BRIGHT <15..255> | VF FPS <1..25>");
            Serial.println("[VF]       VF LEVEL ON|OFF|CAL | VF LEVEL AXES <spec> | VF LEVEL OFFSET <r> <p>");
            Serial.println("[VF]       VF CLEAN ON|OFF | VF IMU");
        }
        memset(line, 0, sizeof(line));
    }
}

void launchTasks() {
    stopping = false;
    workerDone = false;
    shutterDone = false;
    enabled = true;
    dimmed = false;
    lastFrameMs = millis();
    lastInputMs = millis();

    M5.Display.waitDMA();
    M5.Display.setSwapBytes(true);
    desiredBright = userBright.load();
    syncBrightness();
    Serial.setTxTimeoutMs(0);
    WiFi.setSleep(false);

    blackoutUntil = 0;
    toastUntil = 0;
    toastKind = 0;
    shotPending = false;
    shotInFlight = false;
    savingActive = false;
    fusion.reset();
    fusionLastUs = micros();
    poseFlags = 0;
    portraitDir = 0;
    cleanView = false;

    if (xTaskCreatePinnedToCore(worker, "viewfinder", 16384, nullptr, 2, nullptr, 1) != pdPASS) {
        Serial.println("[VF] task allocation failed");
        stopping = true;
        workerDone = true;
    }
    if (xTaskCreatePinnedToCore(shutterTask, "vf_shutter", 6144, nullptr, 1, nullptr, 0) != pdPASS) {
        Serial.println("[VF] shutter task allocation failed");
        shutterDone = true;
    }
}

void finishStop() {
    M5.Display.waitDMA();
    Serial.setTxTimeoutMs(100);
    enabled = false;
    stopping = false;
    cleanView = false;
    Serial.println("[VF] stopped");
}

}  // namespace

void load(Preferences &prefs) {
    std::lock_guard<std::mutex> guard(configMutex);
    directPair = {};
    if (prefs.isKey("fb_direct"))
        directPair.parse(prefs.getString("fb_direct", "").c_str());
    hasDirect = directPair.ssid[0] != 0;

    const uint8_t f = static_cast<uint8_t>(constrain(prefs.getUChar("fb_fps", 15), 1, 25));
    targetFps = f;
    const uint8_t br = static_cast<uint8_t>(constrain(prefs.getUChar("fb_bright", kDefaultBright), 15, 255));
    userBright = br;
    desiredBright = br;
    levelOn = prefs.getBool("fb_level", false);
    rollOffsetDeg = constrain(prefs.getFloat("fb_roll_off", 0.0f), -30.0f, 30.0f);
    pitchOffsetDeg = constrain(prefs.getFloat("fb_pitch_off", 0.0f), -30.0f, 30.0f);

    const String custom = prefs.getString("vf_axes", "");
    axisMap = vflevel::loadAxes(custom.c_str());

    if (!prefs.isKey("fb_fps")) prefs.putUChar("fb_fps", f);
    if (!prefs.isKey("fb_level")) prefs.putBool("fb_level", false);
    if (!prefs.isKey("fb_roll_off")) prefs.putFloat("fb_roll_off", rollOffsetDeg);
    if (!prefs.isKey("fb_pitch_off")) prefs.putFloat("fb_pitch_off", pitchOffsetDeg);
}

void start(bool forcePairing) {
    if (forcePairing || !hasDirect.load()) {
        pairingMode = true;
        pairCancelReq = false;
    }
    if (!enabled) startRequested = true;
}

void stopBlocking(uint32_t timeoutMs) {
    if (!enabled) return;
    stopping = true;
    const uint32_t t0 = millis();
    while ((!workerDone.load() || !shutterDone.load()) && (millis() - t0 < timeoutMs)) {
        delay(10);
    }
    finishStop();
}

bool active() { return enabled.load(); }
bool isPairing() { return pairingMode.load(); }
bool hasDirectPair() { return hasDirect.load(); }

void drawStatusScreen(const char *title, const char *subtitle, int progressPct) {
    if (enabled.load()) return;
    if (!standbyBuf) {
        standbyBuf = static_cast<uint16_t *>(ps_malloc(W * H * sizeof(uint16_t)));
    }
    M5.Display.waitDMA();
    M5.Display.setSwapBytes(true);
    syncBrightness();
    if (standbyBuf) {
        renderStatusInto(standbyBuf, title, subtitle, progressPct);
        M5.Display.pushImage(0, 0, W, H, standbyBuf);
    } else {
        M5.Display.fillScreen(TFT_BLACK);
        M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
        M5.Display.drawCenterString(title, W / 2, 113);
    }
}

void poll() {
    static uint32_t lastImuMs = 0;
    static uint32_t lastBatMs = 0;
    static vfhud::ShutterButton key1;
    static vfhud::SideButton key2;
    static vfhud::ComboHold comboPair;

    serialCommands();
    const uint32_t now = millis();

    if (lastBatMs == 0 || now - lastBatMs >= 1000) {
        lastBatMs = now;
        readBatteryOnce();
    }

    if (!enabled) {
        if (startRequested) {
            startRequested = false;
            launchTasks();
            return;
        }
        if (key1.sample(!digitalRead(kBtnKey1), now)) {
            wakeScreen();
            startRequested = true;
        }
        return;
    }

    // ---- Onboard button inputs (no external joystick HAT) ----
    if (!stopping) {
        const bool p1 = !digitalRead(kBtnKey1);
        const bool p2 = !digitalRead(kBtnKey2);

        if (comboPair.sample(p1 && p2, now)) {
            wakeScreen();
            key2.cancel();
            if (!pairingMode.load()) {
                pairingMode = true;
                pairCancelReq = false;
                Serial.println("[VF] combo hold -> pairing mode");
            }
        } else if (pairingMode.load()) {
            // While pairing: KEY1 cancels back to previously paired camera (if any).
            if (key1.sample(p1, now) && hasDirect.load()) {
                wakeScreen();
                pairCancelReq = true;
            }
            (void)key2.sample(p2, now);
        } else {
            if (key1.sample(p1, now)) {
                wakeScreen();
                triggerShutter();
            }
            // Suppress single-key KEY2 action while KEY1 is also held for combo re-pair.
            const auto sideAct = key2.sample(p2 && !p1, now);
            if (sideAct == vfhud::SideAction::ToggleLevel) {
                wakeScreen();
                setLevel(!levelOn.load());
            } else if (sideAct == vfhud::SideAction::ToggleClean) {
                wakeScreen();
                setClean(!cleanView.load());
            }
        }
    }

    // ---- 50 Hz IMU fusion ----
    if (now - lastImuMs >= 20) {
        lastImuMs = now;
        float ax = 0, ay = 0, az = 0, gx = 0, gy = 0, gz = 0;
        if (M5.Imu.getAccel(&ax, &ay, &az)) {
            const bool hasGyro = M5.Imu.getGyro(&gx, &gy, &gz);
            const uint32_t nowUs = micros();
            const float dt = (nowUs - fusionLastUs) * 1e-6f;
            fusionLastUs = nowUs;
            fusion.step(axisMap, rollOffsetDeg, pitchOffsetDeg, ax, ay, az, gx, gy, gz, hasGyro, dt);
            if (fusion.valid) {
                rollQ = static_cast<int>(lroundf(fusion.rollDeg * 1000.0f));
                pitchQ = static_cast<int>(lroundf(fusion.pitchDeg * 1000.0f));
                flatXQ = static_cast<int>(lroundf(fusion.flatXDeg * 1000.0f));
                flatYQ = static_cast<int>(lroundf(fusion.flatYDeg * 1000.0f));
                portraitDir = fusion.portrait;
                uint8_t fl = kPoseValid;
                if (fusion.locked) fl |= kPoseLocked;
                if (fusion.overhead) fl |= kPoseOverhead;
                poseFlags = fl;
            }
        }
    }

    // ---- Idle battery protection when disconnected ----
    const uint32_t idleMs = min(now - lastFrameMs.load(), now - lastInputMs);
    if (!stopping) {
        if (!dimmed && idleMs >= kIdleDimMs) {
            dimmed = true;
            desiredBright = min<uint8_t>(userBright.load(), kDimBright);
        } else if (dimmed && (now - lastFrameMs.load()) < 2000) {
            dimmed = false;
            desiredBright = userBright.load();
        }
        if (idleMs >= kIdlePowerOffMs && !charging.load()) {
            Serial.println("[VF] Idle timeout on battery -> power off");
            stopBlocking(2500);
            drawStatusScreen("POWER OFF", "NO SIGNAL TIMEOUT");
            delay(600);
            M5.Display.setBrightness(0);
            WiFi.disconnect(true);
            M5.Power.powerOff();
            esp_deep_sleep_start();
            return;
        }
    }

    if (!stopping) return;
    if (!workerDone.load() || !shutterDone.load()) return;
    if (!digitalRead(kBtnKey1) || !digitalRead(kBtnKey2)) return;
    finishStop();
    drawStatusScreen("STANDBY", "USB CONFIG READY", -1);
}

}  // namespace vf
