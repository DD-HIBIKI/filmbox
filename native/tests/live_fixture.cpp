// Camera-free Linux harness for live_protocol.py. Use a disposable working directory.
#include "fb_wifi_share.hpp"
#include <atomic>
#include <chrono>
#include <iostream>
#include <random>
#include <thread>

int main() {
    using namespace std::chrono_literals;
    fb::WifiShareServer server("media", 0);
    std::vector<uint8_t> pixels(320 * 170 * 3);
    std::mt19937 rng(17);
    for (auto &p : pixels) p = static_cast<uint8_t>(rng());
    if (!server.start()) return 1;
    std::cout << server.port() << std::endl;
    std::atomic<bool> paused{false};
    std::jthread feed([&](std::stop_token stop) {
        while (!stop.stop_requested()) {
            if (!paused) server.publish(pixels.data(), 320, 170, false);
            std::this_thread::sleep_for(40ms);
        }
    });
    std::string cmd;
    while (std::cin >> cmd) {
        bool ok = true;
        if (cmd == "live") server.enable_live();
        else if (cmd == "pause") paused = true;
        else if (cmd == "resume") paused = false;
        else if (cmd == "local") ok = server.begin_capture(false);
        else if (cmd == "remote") ok = server.begin_capture(true);
        else if (cmd == "finish") server.finish_capture();
        else if (cmd == "viewers") {
            std::cout << server.viewers() << std::endl;
            continue;
        } else if (cmd == "stop") break;
        else return 2;
        std::cout << ok << std::endl;
    }
    feed.request_stop();
    feed.join();
    server.stop();
}
