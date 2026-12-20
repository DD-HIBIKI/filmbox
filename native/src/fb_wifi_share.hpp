#pragma once
// FilmBox Native — token-protected LAN Wi-Fi HTTP gallery server + on-screen QR overlay.
// Streams files in 64 KB chunks (never loads MP4s into RAM) and enforces strict path containment.

#include "fb_canvas.hpp"
#include "fb_qr.hpp"
#include "fb_live.hpp"

#include <atomic>
#include <array>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <vector>
#include <cstdint>
#include <filesystem>
#include <string>
#include <thread>

namespace fb {

// Best-effort LAN IPv4 address (UDP connect to 10.255.255.255:1 sends zero packets).
std::string detect_lan_ip();

enum class PairPhase : uint8_t {
    Idle = 0,
    StartingAp,
    WaitingPeer,
    ConfirmCode,
    Approved,
    Done,
    Failed,
};

struct PairSnapshot {
    PairPhase phase = PairPhase::Idle;
    uint32_t sas_code = 0;
    int seconds_left = 0;
    std::string pair_ap_ssid;
    std::string error;
};

class WifiShareServer {
public:
    WifiShareServer(const std::filesystem::path &media_root,
                    uint16_t port = 8765,
                    std::filesystem::path user_luts_dir = {});
    ~WifiShareServer();

    WifiShareServer(const WifiShareServer &) = delete;
    WifiShareServer &operator=(const WifiShareServer &) = delete;

    bool start(std::string *err_out = nullptr);
    void stop() noexcept;

    bool running() const noexcept { return running_.load(); }
    bool consume_luts_changed() noexcept { return luts_changed_.exchange(false); }
    uint16_t port() const noexcept { return bound_port_; }
    const std::string &token() const noexcept { return token_; }
    const std::string &url() const noexcept { return url_; }
    const std::string &host_port() const noexcept { return host_port_; }
    const std::string &error() const noexcept { return error_; }
    const QrCode &qr() const noexcept { return qr_; }

    // Draw crisp pixel-art QR + URL + instructions onto 320x170 RGB565 Canvas.
    void draw_overlay(Canvas &c, bool offer_live = false) const;
    void draw_pair_overlay(Canvas &c) const;
    void enable_live(bool allow_direct = false);
    void start_pairing();
    void cancel_pairing();
    void confirm_pairing();
    void poll_pairing();
    bool pair_ready_for_live() const;
    PairSnapshot pair_snapshot() const;
    void show_notice(std::string_view text);
    int viewers() const noexcept { return viewers_.load(); }
    void publish(const uint8_t *pixels, uint32_t w, uint32_t h, bool bgr);
    bool capture_requested() const noexcept { return shutter_.requested(); }
    bool begin_capture(bool remote) noexcept { return shutter_.begin(remote); }
    void finish_capture() noexcept { shutter_.finish(); }
    void refresh_network();

private:
    struct Frame {
        uint32_t w, h;
        bool bgr;
        std::vector<uint8_t> bytes;
    };
    struct Client {
        std::thread thread;
        int fd = -1;
    };
    std::array<Client, 3> clients_;  // two streams and one snapshot
    int request_fd_ = -1;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::shared_ptr<const Frame> latest_;
    std::atomic<int> viewers_{0};
    std::atomic<bool> live_{false};
    LiveShutter shutter_;
    LiveOsd osd_;  // protected by mu_
    std::chrono::steady_clock::time_point next_battery_check_{};
    std::string live_token_;  // immutable until both server threads have joined
    void dispatch_live(int fd, bool stream, int fps, int quality, int rotate, const std::string &cookie);
    void send_live(int fd, bool stream, int fps, int quality, int rotate, const std::string &cookie);
    void start_mdns();
    void stop_mdns() noexcept;
    void mdns_loop();
    void serve_loop();
    void handle_client(int client_fd);
    bool token_valid(const std::string &candidate) const noexcept;

    std::filesystem::path root_;
    std::filesystem::path canonical_root_;
    std::filesystem::path user_luts_dir_;
    uint16_t requested_port_ = 8765;
    uint16_t bound_port_ = 0;
    std::string token_;
    std::string url_;
    std::string host_port_;
    std::string error_;
    QrCode qr_;

    int listen_fd_ = -1;
    // UI thread only. A privileged systemd socket holds the direct / pairing AP lease.
    enum class DirectLease : uint8_t { None = 0, Direct, Pair };
    int direct_fd_ = -1;
    DirectLease direct_lease_ = DirectLease::None;
    std::string direct_rx_;
    bool allow_direct_ = false;
    void poll_direct_socket();
    void close_direct_socket() noexcept;
    bool open_direct_lease(DirectLease want);
    void update_direct();

    // Scheme A wireless pairing state (protected by mu_).
    PairPhase pair_phase_ = PairPhase::Idle;
    std::string pair_ssid_;
    std::string pair_psk_;
    std::string pair_ap_ssid_;
    std::string pair_error_;
    std::string pair_sid_;
    std::array<uint8_t, 32> pair_shared_{};
    std::array<uint8_t, 16> pair_nonce_{};
    uint32_t pair_sas_ = 0;
    std::chrono::steady_clock::time_point pair_deadline_{};
    std::chrono::steady_clock::time_point pair_done_at_{};
    void wipe_pair_secrets_locked() noexcept;
    void handle_pair_request(int client_fd, std::string_view method,
                             std::string_view path_part, std::string_view query_part);
    std::atomic<bool> running_{false};
    std::atomic<bool> luts_changed_{false};
    std::thread thread_;
    std::thread mdns_thread_;
    std::atomic<bool> mdns_running_{false};
    int mdns_fd_ = -1;
    std::string mdns_ip_;
};

}  // namespace fb
