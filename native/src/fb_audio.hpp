#pragma once
// FilmBox Native — Fujifilm X100 Mechanical Audio Foley Engine.
// Uses a persistent low-latency raw-PCM `aplay` stream on the onboard ALSA device
// (e.g. `plughw:CARD=ES8389Audio,DEV=0`, 40 ms buffer / 10 ms period) so Cardputer Zero's
// hardware Class-D speaker amp (`spk-mute-switch`) stays awake and unmuted with <20 ms
// trigger latency and zero startup-mute clipping of short mechanical shutter/dial clicks.
// Cleanly suspends/closes during video recording (or when muted) and on shutdown.

#include "fb_log.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fb {

enum class SoundId : size_t {
    Shutter = 0,
    DialTick = 1,
    FilmWind = 2,
    FilmRewind = 3,
    Count = 4,
};

namespace audio_detail {

inline constexpr uint32_t kSampleRate = 48000u;
inline constexpr double kPi = 3.14159265358979323846;

inline float next_noise(uint32_t &state) noexcept {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return static_cast<float>(static_cast<int32_t>(state)) / 2147483648.0f;
}

inline void append_u16_le(std::vector<uint8_t> &out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

inline void append_u32_le(std::vector<uint8_t> &out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

inline std::vector<uint8_t> encode_wav_mono16(const std::vector<int16_t> &samples, uint32_t rate) {
    const uint32_t data_bytes = static_cast<uint32_t>(samples.size() * sizeof(int16_t));
    std::vector<uint8_t> wav;
    wav.reserve(44u + data_bytes);
    const char *riff = "RIFF";
    wav.insert(wav.end(), riff, riff + 4);
    append_u32_le(wav, 36u + data_bytes);
    const char *wave = "WAVEfmt ";
    wav.insert(wav.end(), wave, wave + 8);
    append_u32_le(wav, 16u);
    append_u16_le(wav, 1u);
    append_u16_le(wav, 1u);
    append_u32_le(wav, rate);
    append_u32_le(wav, rate * 2u);
    append_u16_le(wav, 2u);
    append_u16_le(wav, 16u);
    const char *data = "data";
    wav.insert(wav.end(), data, data + 4);
    append_u32_le(wav, data_bytes);
    for (int16_t s : samples) {
        append_u16_le(wav, static_cast<uint16_t>(s));
    }
    return wav;
}

// Constant-0-dB-peak-gain 2nd-order RBJ biquad bandpass filter for physical mechanical acoustics.
// Produces dry, heavily damped metallic/chassis/ratchet resonances with zero electronic "beepiness".
struct BiquadBp {
    float b0 = 0.0f, b1 = 0.0f, b2 = 0.0f, a1 = 0.0f, a2 = 0.0f;
    float z1 = 0.0f, z2 = 0.0f;

    void configure(double freq_hz, double q, double rate = static_cast<double>(kSampleRate)) noexcept {
        const double w0 = 2.0 * kPi * std::clamp(freq_hz, 40.0, rate * 0.45) / rate;
        const double sn = std::sin(w0);
        const double cs = std::cos(w0);
        const double alpha = sn / (2.0 * std::max(0.3, q));
        const double inv_a0 = 1.0 / (1.0 + alpha);
        b0 = static_cast<float>(alpha * inv_a0);
        b1 = 0.0f;
        b2 = static_cast<float>(-alpha * inv_a0);
        a1 = static_cast<float>((-2.0 * cs) * inv_a0);
        a2 = static_cast<float>((1.0 - alpha) * inv_a0);
        z1 = 0.0f;
        z2 = 0.0f;
    }

    inline float step(float x) noexcept {
        const float y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
};

// Physically modeled Fujifilm X100 mechanical Foley synthesis (48 kHz mono S16_LE).
// Uses broadband impulses & friction noise shaped through damped biquad resonant modes
// (zero ringing sine tones) tuned for both authenticity and clarity on 0.5W handheld speakers.
inline std::vector<int16_t> synth_pcm(SoundId id) {
    std::vector<float> buf;
    uint32_t rng = 0x51A7E101u + static_cast<uint32_t>(id) * 0x9E3779B9u;

    auto highpass = [](std::vector<float> &x, float alpha) {
        float prev_in = 0.0f;
        float prev_out = 0.0f;
        for (float &v : x) {
            float y = alpha * (prev_out + v - prev_in);
            prev_in = v;
            prev_out = y;
            v = y;
        }
    };

    auto normalize_peak = [](std::vector<float> &x, float target_peak) {
        float pk = 0.0f;
        for (float v : x) pk = std::max(pk, std::abs(v));
        if (pk > 1e-5f) {
            float g = target_peak / pk;
            for (float &v : x) v *= g;
        }
    };

    if (id == SoundId::Shutter) {
        // Authentic Fujifilm X100 central leaf shutter (~76 ms):
        // Ultra-dry, whisper-crisp 5-blade titanium close snap ("k-tsik") + 19.5 ms reopen click.
        const size_t n = static_cast<size_t>(kSampleRate * 0.076);
        buf.assign(n, 0.0f);
        BiquadBp bp_body, bp_mid, bp_blade, bp_air;
        bp_body.configure(680.0, 2.2);
        bp_mid.configure(1420.0, 2.6);
        bp_blade.configure(3100.0, 3.2);
        bp_air.configure(6100.0, 2.4);

        BiquadBp bp2_body, bp2_blade, bp2_air;
        bp2_body.configure(920.0, 2.1);
        bp2_blade.configure(3750.0, 3.4);
        bp2_air.configure(6900.0, 2.3);

        for (size_t i = 0; i < n; ++i) {
            const double t = static_cast<double>(i) / kSampleRate;

            // Event 1: leaf blades snap shut at t = 0 ms (sub-ms mechanical impact + 2.5 ms metallic shear)
            const float imp1 = (i < 4u) ? (1.0f - static_cast<float>(i) * 0.22f) : 0.0f;
            const float n1 = next_noise(rng);
            const float exc1_body = imp1 * 0.85f + n1 * static_cast<float>(std::exp(-440.0 * t)) * 0.65f;
            const float exc1_hi = imp1 * 1.15f + n1 * static_cast<float>(std::exp(-1150.0 * t)) * 1.10f;
            float v = 0.72f * bp_body.step(exc1_body) +
                      0.68f * bp_mid.step(exc1_body) +
                      1.05f * bp_blade.step(exc1_hi) +
                      0.82f * bp_air.step(exc1_hi);

            // Event 2: leaf blades snap open at t = 19.5 ms (slightly lighter, crisper return)
            if (t >= 0.0195) {
                const double s = t - 0.0195;
                const size_t si = i - static_cast<size_t>(kSampleRate * 0.0195);
                const float imp2 = (si < 3u) ? (0.85f - static_cast<float>(si) * 0.25f) : 0.0f;
                const float n2 = next_noise(rng);
                const float exc2_body = imp2 * 0.55f + n2 * static_cast<float>(std::exp(-560.0 * s)) * 0.42f;
                const float exc2_hi = imp2 * 0.95f + n2 * static_cast<float>(std::exp(-1380.0 * s)) * 0.92f;
                v += 0.45f * bp2_body.step(exc2_body) +
                     0.88f * bp2_blade.step(exc2_hi) +
                     0.72f * bp2_air.step(exc2_hi);
            }

            // Event 3: tiny aperture return-spring micro-settle at t = 35 ms
            if (t >= 0.035 && t < 0.044) {
                const double u = t - 0.035;
                v += 0.14f * next_noise(rng) * static_cast<float>(std::exp(-1600.0 * u));
            }

            const float tail = (t > 0.068) ? static_cast<float>(std::max(0.0, (0.076 - t) / 0.008)) : 1.0f;
            buf[i] = v * tail;
        }
        highpass(buf, 0.93f);
        normalize_peak(buf, 0.95f);
    } else if (id == SoundId::DialTick) {
        // Machined metal aperture/EV dial ball-detent "tk" (~18 ms, crisp tactile snap, zero tone)
        const size_t n = static_cast<size_t>(kSampleRate * 0.018);
        buf.assign(n, 0.0f);
        BiquadBp bp_lo, bp_mid, bp_hi;
        bp_lo.configure(1120.0, 2.0);
        bp_mid.configure(2550.0, 3.0);
        bp_hi.configure(5100.0, 2.2);

        for (size_t i = 0; i < n; ++i) {
            const double t = static_cast<double>(i) / kSampleRate;
            const float imp = (i < 3u) ? (1.0f - static_cast<float>(i) * 0.30f) : 0.0f;
            const float nr = next_noise(rng);
            const float exc_lo = imp * 0.70f + nr * static_cast<float>(std::exp(-720.0 * t)) * 0.45f;
            const float exc_hi = imp * 1.05f + nr * static_cast<float>(std::exp(-1650.0 * t)) * 0.85f;
            float v = 0.55f * bp_lo.step(exc_lo) +
                      0.95f * bp_mid.step(exc_hi) +
                      0.78f * bp_hi.step(exc_hi);
            const float tail = (t > 0.014) ? static_cast<float>(std::max(0.0, (0.018 - t) / 0.004)) : 1.0f;
            buf[i] = v * tail;
        }
        highpass(buf, 0.93f);
        normalize_peak(buf, 0.74f);
    } else if (id == SoundId::FilmWind) {
        // Authentic 35mm mechanical film-advance transport (~240 ms):
        // Dry celluloid-on-felt friction bed + 11 rapid non-tonal brass ratchet clicks + firm stop-pawl clack.
        const size_t n = static_cast<size_t>(kSampleRate * 0.240);
        buf.assign(n, 0.0f);
        static constexpr std::array<double, 11> kTeeth{
            0.008, 0.023, 0.037, 0.052, 0.067, 0.083, 0.098, 0.114, 0.130, 0.147, 0.164
        };
        static constexpr std::array<float, 11> kToothGain{
            0.78f, 0.92f, 0.86f, 1.00f, 0.88f, 0.96f, 0.84f, 0.98f, 0.90f, 0.94f, 0.82f
        };

        BiquadBp bp_slide_lo, bp_slide_hi;
        bp_slide_lo.configure(1650.0, 0.95);
        bp_slide_hi.configure(4300.0, 1.25);

        BiquadBp bp_rat_lo, bp_rat_mid, bp_rat_hi;
        bp_rat_lo.configure(1180.0, 2.2);
        bp_rat_mid.configure(2680.0, 2.9);
        bp_rat_hi.configure(5400.0, 2.3);

        BiquadBp bp_stop_lo, bp_stop_mid, bp_stop_hi;
        bp_stop_lo.configure(820.0, 2.3);
        bp_stop_mid.configure(2250.0, 3.0);
        bp_stop_hi.configure(4800.0, 2.4);

        for (size_t i = 0; i < n; ++i) {
            const double t = static_cast<double>(i) / kSampleRate;

            // Layer A: dry celluloid strip & velvet light-trap slide friction (0..188 ms)
            const float n_slide = next_noise(rng);
            float slide_env = 0.0f;
            if (t < 0.188) {
                const double s = std::sin(kPi * t / 0.188);
                slide_env = static_cast<float>(std::pow(std::max(0.0, s), 0.72));
            }
            const float bed = slide_env * (0.26f * bp_slide_lo.step(n_slide) + 0.22f * bp_slide_hi.step(n_slide));

            // Layer B: 11 brass sprocket ratchet teeth (broadband micro-impulses, zero pitched beeps)
            float rat_exc = 0.0f;
            const float n_rat = next_noise(rng);
            for (size_t k = 0; k < kTeeth.size(); ++k) {
                const double dt = t - kTeeth[k];
                if (dt >= 0.0 && dt < 0.011) {
                    const float imp = (dt < 0.00012) ? 0.85f : 0.0f;
                    rat_exc += kToothGain[k] * (imp + n_rat * static_cast<float>(std::exp(-1100.0 * dt)) * 0.95f);
                }
            }
            const float ratchet = 0.42f * bp_rat_lo.step(rat_exc) +
                                  0.78f * bp_rat_mid.step(rat_exc) +
                                  0.64f * bp_rat_hi.step(rat_exc);

            // Layer C: firm end-of-stroke wind-lever / take-up pawl stop latch at t = 192 ms
            float stop_exc = 0.0f;
            if (t >= 0.192) {
                const double dt = t - 0.192;
                const float imp = (dt < 0.00015) ? 1.15f : 0.0f;
                stop_exc = imp + next_noise(rng) * static_cast<float>(std::exp(-680.0 * dt)) * 1.05f;
            }
            const float latch = 0.62f * bp_stop_lo.step(stop_exc) +
                                0.90f * bp_stop_mid.step(stop_exc) +
                                0.66f * bp_stop_hi.step(stop_exc);

            const float tail = (t > 0.222) ? static_cast<float>(std::max(0.0, (0.240 - t) / 0.018)) : 1.0f;
            buf[i] = (bed + ratchet + latch) * tail;
        }
        highpass(buf, 0.93f);
        normalize_peak(buf, 0.84f);
    } else if (id == SoundId::FilmRewind) {
        // 36-frame roll complete motorized 35mm canister rewind (~580 ms):
        // Mechanical gear-whirr + sprocket flutter + dry film-leader whip-snap into cassette.
        const size_t n = static_cast<size_t>(kSampleRate * 0.580);
        buf.assign(n, 0.0f);
        BiquadBp bp_gear_lo, bp_gear_mid, bp_gear_hi, bp_snap_mid, bp_snap_hi;
        bp_gear_lo.configure(920.0, 2.4);
        bp_gear_mid.configure(2050.0, 2.1);
        bp_gear_hi.configure(4400.0, 1.6);
        bp_snap_mid.configure(1950.0, 2.6);
        bp_snap_hi.configure(4600.0, 2.2);

        double gear_phase = 0.0;
        for (size_t i = 0; i < n; ++i) {
            const double t = static_cast<double>(i) / kSampleRate;
            double speed = 0.0;
            if (t < 0.075) speed = t / 0.075;
            else if (t < 0.43) speed = 1.0 + 0.28 * ((t - 0.075) / 0.355);  // speeds up as spool empties
            else if (t < 0.50) speed = std::max(0.0, 1.28 * (1.0 - (t - 0.43) / 0.07));

            // Rapid mechanical sprocket tooth pulse train (34..52 Hz) modulating broadband gear noise
            gear_phase += (34.0 + 18.0 * speed) / kSampleRate;
            const double frac = gear_phase - std::floor(gear_phase);
            const float tooth = (frac < 0.18) ? static_cast<float>(1.0 - frac / 0.18) : 0.18f;

            const float nr = next_noise(rng);
            const float gear_exc = static_cast<float>(speed) * (0.35f + 0.85f * tooth) * nr;
            float v = 0.65f * bp_gear_lo.step(gear_exc) +
                      0.82f * bp_gear_mid.step(gear_exc) +
                      0.55f * bp_gear_hi.step(gear_exc);

            // Film leader whip-snap cleanly into cassette at t = 505 ms
            if (t >= 0.505) {
                const double s = t - 0.505;
                const float imp = (s < 0.00018) ? 1.2f : 0.0f;
                const float snap_exc = imp + next_noise(rng) * static_cast<float>(std::exp(-880.0 * s)) * 1.15f;
                v += 0.85f * bp_snap_mid.step(snap_exc) + 0.78f * bp_snap_hi.step(snap_exc);
            }

            const float tail = (t > 0.555) ? static_cast<float>(std::max(0.0, (0.580 - t) / 0.025)) : 1.0f;
            buf[i] = v * tail;
        }
        highpass(buf, 0.93f);
        normalize_peak(buf, 0.86f);
    }

    std::vector<int16_t> pcm(buf.size());
    for (size_t i = 0; i < buf.size(); ++i) {
        float clamped = std::clamp(buf[i], -0.98f, 0.98f);
        pcm[i] = static_cast<int16_t>(std::lround(clamped * 32767.0f));
    }
    return pcm;
}

inline std::string trim_ws(std::string s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

// Parse optional user custom WAV override (~/.config/filmbox/shutter.wav) into 48 kHz mono S16_LE.
inline std::vector<int16_t> load_wav_pcm48k(const std::filesystem::path &path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    std::vector<uint8_t> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (raw.size() < 44u || std::memcmp(raw.data(), "RIFF", 4) != 0 ||
        std::memcmp(raw.data() + 8, "WAVE", 4) != 0) {
        return {};
    }
    auto u16 = [&](size_t o) -> uint16_t {
        return static_cast<uint16_t>(raw[o] | (static_cast<uint16_t>(raw[o + 1]) << 8));
    };
    auto u32 = [&](size_t o) -> uint32_t {
        return static_cast<uint32_t>(raw[o]) | (static_cast<uint32_t>(raw[o + 1]) << 8) |
               (static_cast<uint32_t>(raw[o + 2]) << 16) | (static_cast<uint32_t>(raw[o + 3]) << 24);
    };
    uint16_t fmt = 0, ch = 0, bps = 0;
    uint32_t rate = 0;
    size_t data_off = 0, data_len = 0;
    size_t pos = 12;
    while (pos + 8 <= raw.size()) {
        uint32_t sz = u32(pos + 4);
        if (std::memcmp(raw.data() + pos, "fmt ", 4) == 0 && pos + 24 <= raw.size()) {
            fmt = u16(pos + 8);
            ch = u16(pos + 10);
            rate = u32(pos + 12);
            bps = u16(pos + 22);
        } else if (std::memcmp(raw.data() + pos, "data", 4) == 0) {
            data_off = pos + 8;
            data_len = std::min<size_t>(sz, raw.size() - data_off);
        }
        pos += 8u + sz + (sz & 1u);
    }
    if (fmt != 1 || bps != 16 || (ch != 1 && ch != 2) || rate < 8000 || rate > 96000 || data_len < 2u) {
        return {};
    }
    const size_t src_frames = data_len / (2u * ch);
    if (src_frames == 0 || src_frames > rate * 3u) return {};
    std::vector<int16_t> mono(src_frames);
    for (size_t i = 0; i < src_frames; ++i) {
        const size_t o = data_off + i * 2u * ch;
        int32_t s0 = static_cast<int16_t>(u16(o));
        if (ch == 2) {
            int32_t s1 = static_cast<int16_t>(u16(o + 2));
            mono[i] = static_cast<int16_t>((s0 + s1) / 2);
        } else {
            mono[i] = static_cast<int16_t>(s0);
        }
    }
    if (rate == kSampleRate) return mono;
    const size_t dst_frames = static_cast<size_t>(
        (static_cast<uint64_t>(src_frames) * kSampleRate) / rate);
    std::vector<int16_t> out(dst_frames);
    for (size_t i = 0; i < dst_frames; ++i) {
        double sf = static_cast<double>(i) * static_cast<double>(rate) / static_cast<double>(kSampleRate);
        size_t i0 = std::min(src_frames - 1u, static_cast<size_t>(sf));
        size_t i1 = std::min(src_frames - 1u, i0 + 1u);
        double frac = sf - static_cast<double>(i0);
        out[i] = static_cast<int16_t>(std::lround(mono[i0] * (1.0 - frac) + mono[i1] * frac));
    }
    return out;
}

}  // namespace audio_detail

inline std::vector<uint8_t> build_wav_bytes(SoundId id) {
    return audio_detail::encode_wav_mono16(audio_detail::synth_pcm(id), audio_detail::kSampleRate);
}

// Detect preferred onboard ALSA playback device (e.g. "plughw:CARD=ES8389Audio,DEV=0"),
// avoiding HDMI sinks (vc4hdmi) that fail with ENOTSUPP when handheld.
inline std::string detect_alsa_playback_device() {
    if (const char *env = std::getenv("FILMBOX_PLAYBACK_DEVICE"); env != nullptr) {
        std::string v = audio_detail::trim_ws(env);
        if (v.empty() || v == "none" || v == "off" || v == "0") return "";
        return v;
    }

#if defined(_WIN32)
    return "";
#else
    std::map<int, std::string> card_ids;
    {
        std::ifstream in("/proc/asound/cards");
        std::string line;
        while (std::getline(in, line)) {
            size_t lb = line.find('[');
            size_t rb = line.find(']', lb == std::string::npos ? 0 : lb + 1);
            if (lb == std::string::npos || rb == std::string::npos) continue;
            char *end = nullptr;
            long idx = std::strtol(line.c_str(), &end, 10);
            if (!end || end == line.c_str()) continue;
            std::string cid = audio_detail::trim_ws(line.substr(lb + 1, rb - lb - 1));
            if (!cid.empty()) card_ids[static_cast<int>(idx)] = cid;
        }
    }

    struct PlaybackCand {
        int rank = 100;
        std::string dev;
    };
    std::vector<PlaybackCand> cands;
    {
        std::ifstream in("/proc/asound/pcm");
        std::string line;
        while (std::getline(in, line)) {
            if (line.find("playback") == std::string::npos) continue;
            int card = -1, dev = -1;
            if (std::sscanf(line.c_str(), "%d-%d:", &card, &dev) != 2) continue;
            auto it = card_ids.find(card);
            if (it == card_ids.end()) continue;
            const std::string &cid = it->second;
            std::string low = cid;
            for (char &c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

            int rank = 20;
            if (low.find("es8389") != std::string::npos || low.find("cardputer") != std::string::npos) {
                rank = 0;
            } else if (low.find("headphone") != std::string::npos || low.find("usb") != std::string::npos ||
                       low.find("codec") != std::string::npos || low.find("audio") != std::string::npos) {
                rank = 5;
            } else if (low.find("hdmi") != std::string::npos) {
                rank = 90;
            }
            cands.push_back({rank, "plughw:CARD=" + cid + ",DEV=" + std::to_string(dev)});
        }
    }

    if (cands.empty()) return "";
    std::sort(cands.begin(), cands.end(), [](const PlaybackCand &a, const PlaybackCand &b) {
        return a.rank < b.rank;
    });
    return cands.front().dev;
#endif
}

// Persistent low-latency polyphonic PCM SoundEngine.
// Keeps ES8389Audio speaker amp warm while enabled so 28 ms dial clicks & 96 ms X100 leaf
// shutter clicks play immediately (<20 ms) without getting swallowed by amp unmute delay.
class SoundEngine {
public:
    SoundEngine() = default;
    ~SoundEngine() { shutdown(); }

    SoundEngine(const SoundEngine &) = delete;
    SoundEngine &operator=(const SoundEngine &) = delete;

    void init(const std::filesystem::path &user_config_dir = {}, bool start_enabled = true) {
        playback_dev_ = detect_alsa_playback_device();
        use_pipewire_ = detect_pipewire_available();
        for (size_t i = 0; i < static_cast<size_t>(SoundId::Count); ++i) {
            clips_[i] = audio_detail::synth_pcm(static_cast<SoundId>(i));
        }

        // Optional user override: ~/.config/filmbox/shutter.wav
        if (!user_config_dir.empty()) {
            std::error_code ec;
            auto custom = user_config_dir / "shutter.wav";
            if (std::filesystem::is_regular_file(custom, ec)) {
                auto pcm = audio_detail::load_wav_pcm48k(custom);
                if (!pcm.empty()) {
                    clips_[static_cast<size_t>(SoundId::Shutter)] = std::move(pcm);
                }
            }
        }

        initialized_ = true;
        desired_on_.store(start_enabled, std::memory_order_relaxed);
#if !defined(_WIN32)
        if (use_pipewire_ || !playback_dev_.empty()) {
            log_event("AUDIO", std::string("persistent_pcm backend=") +
                                   (use_pipewire_ ? "pipewire(pw-cat)" : ("alsa(" + playback_dev_ + ")")) +
                                   " enabled=" + (start_enabled ? "1" : "0"));
            if (start_enabled) start_stream();
        }
#endif
    }

    const std::string &playback_device() const noexcept { return playback_dev_; }
    bool using_pipewire() const noexcept { return use_pipewire_; }

    // Keep playback stream awake only when sound is enabled and not suspended (e.g. during video rec).
    void set_enabled(bool on) {
        desired_on_.store(on, std::memory_order_relaxed);
        if (!initialized_) return;
#if !defined(_WIN32)
        if (on && !suspended_.load(std::memory_order_relaxed)) {
            start_stream();
        } else {
            stop_stream();
        }
#endif
    }

    void suspend() {
        suspended_.store(true, std::memory_order_relaxed);
#if !defined(_WIN32)
        stop_stream();
#endif
    }

    void resume() {
        suspended_.store(false, std::memory_order_relaxed);
#if !defined(_WIN32)
        if (initialized_ && desired_on_.load(std::memory_order_relaxed)) {
            start_stream();
        }
#endif
    }

    void shutdown() noexcept {
#if !defined(_WIN32)
        stop_stream();
#endif
        initialized_ = false;
    }

    void reap() noexcept {
#if !defined(_WIN32)
        while (::waitpid(-1, nullptr, WNOHANG) > 0) {}
#endif
    }

    // Lock-light polyphonic sound trigger (<0.01 ms on main thread, never blocks UI!).
    void play(SoundId id, bool enabled) noexcept {
        if (!enabled || !initialized_ || suspended_.load(std::memory_order_relaxed)) return;
        const size_t idx = static_cast<size_t>(id);
        if (idx >= clips_.size() || clips_[idx].empty()) return;
#if !defined(_WIN32)
        if (!worker_running_.load(std::memory_order_relaxed)) {
            start_stream();
        }
        std::lock_guard<std::mutex> lock(mu_);
        // Cap simultaneous voices at 6; coalesce rapid dial clicks cleanly
        if (id == SoundId::DialTick) {
            for (auto &v : voices_) {
                if (v.id == SoundId::DialTick && v.pos < 1200u) {
                    v.pos = 0;  // Restart recent dial tick for crisp rapid scrolling
                    return;
                }
            }
        }
        if (voices_.size() >= 6u) {
            voices_.erase(voices_.begin());
        }
        voices_.push_back({id, 0u});
#else
        (void)id;
#endif
    }

private:
    struct Voice {
        SoundId id;
        size_t pos;
    };

    static bool detect_pipewire_available() {
#if defined(_WIN32)
        return false;
#else
        if (const char *env = std::getenv("FILMBOX_PLAYBACK_DEVICE"); env && *env) return false;
        std::error_code ec;
        if (::access("/usr/bin/pw-cat", X_OK) != 0) return false;
        std::filesystem::path sock = std::filesystem::path(runtime_dir_for_uid()) / "pipewire-0";
        return std::filesystem::exists(sock, ec);
#endif
    }

#if !defined(_WIN32)
    static std::string runtime_dir_for_uid() {
        if (const char *env = std::getenv("XDG_RUNTIME_DIR"); env && *env) return env;
        return "/run/user/" + std::to_string(::getuid());
    }

    void start_stream() {
        if (worker_running_.load(std::memory_order_relaxed) || (!use_pipewire_ && playback_dev_.empty())) return;
        const auto now = std::chrono::steady_clock::now();
        if (has_started_once_ && now - last_start_attempt_ < std::chrono::milliseconds(1500)) return;
        if (worker_.joinable()) worker_.join();
        has_started_once_ = true;
        last_start_attempt_ = now;
        stop_flag_.store(false, std::memory_order_relaxed);
        worker_running_.store(true, std::memory_order_relaxed);
        worker_ = std::thread([this]() { feeder_loop(); });
    }

    void stop_stream() noexcept {
        stop_flag_.store(true, std::memory_order_relaxed);
        if (worker_.joinable()) {
            worker_.join();
        }
        worker_running_.store(false, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(mu_);
            voices_.clear();
        }
    }

    static bool write_all_fd(int fd, const void *buf, size_t len) noexcept {
        const uint8_t *p = static_cast<const uint8_t *>(buf);
        size_t off = 0;
        while (off < len) {
            ssize_t n = ::write(fd, p + off, len - off);
            if (n < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (n == 0) return false;
            off += static_cast<size_t>(n);
        }
        return true;
    }

    void feeder_loop() {
        // 5 ms chunks (240 samples = 480 B) + 4 KB OS pipe cap + monotonic wall-clock pacing
        // eliminates Linux's 64 KB (683 ms!) default pipe buffer queue -> <25 ms trigger-to-speaker latency!
        constexpr size_t kChunkFrames = 240u;  // 5 ms at 48 kHz
        constexpr auto kChunkDur = std::chrono::microseconds(5000);
        std::array<int16_t, kChunkFrames> mix_buf{};

        int pfd[2] = {-1, -1};
        if (::pipe2(pfd, O_CLOEXEC) != 0) {
            worker_running_.store(false, std::memory_order_relaxed);
            return;
        }
#ifdef F_SETPIPE_SZ
        // Shrink kernel pipe from default 64 KB (683 ms) down to 1 page (4 KB = 42 ms max).
        (void)::fcntl(pfd[1], F_SETPIPE_SZ, 4096);
#endif

        // Keep read end inheritable by child pw-cat / aplay
        int rflags = ::fcntl(pfd[0], F_GETFD);
        if (rflags >= 0) ::fcntl(pfd[0], F_SETFD, rflags & ~FD_CLOEXEC);

        pid_t pid = ::fork();
        if (pid < 0) {
            ::close(pfd[0]);
            ::close(pfd[1]);
            worker_running_.store(false, std::memory_order_relaxed);
            return;
        }
        if (pid == 0) {
            // Child process: terminate immediately if parent thread/process dies
            ::prctl(PR_SET_PDEATHSIG, SIGTERM);
            ::dup2(pfd[0], STDIN_FILENO);
            if (pfd[0] > STDERR_FILENO) ::close(pfd[0]);
            if (pfd[1] >= 0) ::close(pfd[1]);
            int devnull = ::open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                ::dup2(devnull, STDOUT_FILENO);
                ::dup2(devnull, STDERR_FILENO);
                if (devnull > STDERR_FILENO) ::close(devnull);
            }
            if (use_pipewire_) {
                std::string xdg = runtime_dir_for_uid();
                ::setenv("XDG_RUNTIME_DIR", xdg.c_str(), 0);
                // Stream raw 48 kHz mono S16_LE directly into PipeWire at 10 ms target latency!
                ::execlp("pw-cat", "pw-cat",
                         "-p", "--raw",
                         "--rate", "48000",
                         "--channels", "1",
                         "--format", "s16",
                         "--latency", "10ms",
                         "--media-role", "Notification",
                         "-",
                         static_cast<char *>(nullptr));
            }
            if (!playback_dev_.empty()) {
                // Direct ALSA fallback when PipeWire is absent (e.g. headless Lite OS)
                ::execlp("aplay", "aplay", "-q",
                         "-D", playback_dev_.c_str(),
                         "-t", "raw",
                         "-f", "S16_LE",
                         "-r", "48000",
                         "-c", "1",
                         "-B", "20000",
                         "-F", "5000",
                         static_cast<char *>(nullptr));
            }
            ::_exit(127);
        }

        ::close(pfd[0]);
        int write_fd = pfd[1];

        // Pre-prime only 10 ms (2 chunks) of silence, then pace strictly at 5 ms wall-clock cadence
        // so the kernel pipe stays virtually empty (<10 ms queued) and shutter/key clicks fire instantly!
        auto next_tick = std::chrono::steady_clock::now() - kChunkDur * 2;
        while (!stop_flag_.load(std::memory_order_relaxed)) {
            mix_buf.fill(0);
            {
                std::lock_guard<std::mutex> lock(mu_);
                for (size_t vi = 0; vi < voices_.size();) {
                    auto &v = voices_[vi];
                    const auto &pcm = clips_[static_cast<size_t>(v.id)];
                    const size_t avail = (v.pos < pcm.size()) ? (pcm.size() - v.pos) : 0u;
                    const size_t take = std::min(kChunkFrames, avail);
                    for (size_t i = 0; i < take; ++i) {
                        int32_t sum = static_cast<int32_t>(mix_buf[i]) + static_cast<int32_t>(pcm[v.pos + i]);
                        mix_buf[i] = static_cast<int16_t>(std::clamp(sum, -32767, 32767));
                    }
                    v.pos += take;
                    if (v.pos >= pcm.size()) {
                        voices_.erase(voices_.begin() + static_cast<ptrdiff_t>(vi));
                    } else {
                        ++vi;
                    }
                }
            }
            if (!write_all_fd(write_fd, mix_buf.data(), mix_buf.size() * sizeof(int16_t))) {
                break;
            }
            next_tick += kChunkDur;
            const auto now = std::chrono::steady_clock::now();
            if (next_tick > now) {
                std::this_thread::sleep_until(next_tick);
            } else if (now - next_tick > std::chrono::milliseconds(20)) {
                // Re-anchor after a heavy stall so we never burst-fill the pipe buffer
                next_tick = now;
            }
        }

        ::close(write_fd);
        int st = 0;
        for (int i = 0; i < 20; ++i) {
            if (::waitpid(pid, &st, WNOHANG) != 0) {
                pid = -1;
                break;
            }
            ::usleep(5000);
        }
        if (pid > 0) {
            ::kill(pid, SIGTERM);
            while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        }
        worker_running_.store(false, std::memory_order_relaxed);
    }
#endif

    std::string playback_dev_;
    bool use_pipewire_ = false;
    std::array<std::vector<int16_t>, static_cast<size_t>(SoundId::Count)> clips_{};
    bool initialized_ = false;
    std::atomic<bool> desired_on_{true};
    std::atomic<bool> suspended_{false};
    std::atomic<bool> stop_flag_{false};
    std::atomic<bool> worker_running_{false};
    bool has_started_once_ = false;
    std::chrono::steady_clock::time_point last_start_attempt_{};
    std::mutex mu_;
    std::vector<Voice> voices_;
    std::thread worker_;
};

}  // namespace fb
