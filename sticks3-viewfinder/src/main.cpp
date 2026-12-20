// FilmBox StickS3 Standalone Direct Viewfinder
// Direct-AP-only companion firmware for Cardputer Zero FilmBox — zero LAN setup, zero external joystick.
//
// Controls (M5StickS3 onboard buttons):
//   - KEY1 (Front, GPIO11) short press: Shutter (or cancel re-pairing)
//   - KEY2 (Side,  GPIO12) short press: Toggle multi-axis electronic level
//   - KEY2 (Side,  GPIO12) long  press: Toggle clean view (hide/restore all overlays)
//   - Hold KEY2 at power-on (or hold KEY1+KEY2 for 1.5 s): Wireless pair with a FilmBox camera

#include "vf_stream.h"

#include <ArduinoOTA.h>
#include <M5Unified.h>
#include <Preferences.h>
#include <WiFi.h>
#include <atomic>

namespace {

constexpr int kBtnKey1 = 11;
constexpr int kBtnKey2 = 12;

bool otaReady = false;
std::atomic<int> pendingWifiEvent{-1};

void onWiFiEvent(WiFiEvent_t event) {
    if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP || event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
        pendingWifiEvent = static_cast<int>(event);
    }
}

void setupOTA() {
    if (otaReady) return;
    ArduinoOTA.setHostname("filmbox-vf");
    ArduinoOTA.setPassword("filmbox_ota");
    ArduinoOTA.setPort(3232);
    ArduinoOTA.setMdnsEnabled(false);

    ArduinoOTA.onStart([]() {
        Serial.println("[OTA] Start");
        vf::stopBlocking(2500);
        vf::drawStatusScreen("OTA UPDATE", "DO NOT POWER OFF", 0);
    });
    ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
        static int lastPct = -1;
        const int pct = total ? static_cast<int>((progress * 100u) / total) : 0;
        if (pct / 5 != lastPct / 5) {
            lastPct = pct;
            vf::drawStatusScreen("OTA UPDATE", "FLASHING FIRMWARE", pct);
        }
    });
    ArduinoOTA.onEnd([]() {
        Serial.println("[OTA] Complete, rebooting");
        vf::drawStatusScreen("OTA DONE", "REBOOTING...", 100);
    });
    ArduinoOTA.onError([](ota_error_t err) {
        Serial.printf("[OTA] Error %u\n", static_cast<unsigned>(err));
        vf::drawStatusScreen("OTA ERROR", "RESUMING VIEWFINDER");
        delay(1200);
        vf::start(false);
    });
    ArduinoOTA.begin();
    otaReady = true;
    Serial.printf("[OTA] Ready at %s:3232\n", WiFi.localIP().toString().c_str());
}

void serviceWifiEvents() {
    const int ev = pendingWifiEvent.exchange(-1);
    if (ev < 0) return;
    if (ev == ARDUINO_EVENT_WIFI_STA_GOT_IP) {
        Serial.printf("[WiFi] Connected IP=%s pairing=%d\n",
                      WiFi.localIP().toString().c_str(),
                      static_cast<int>(vf::isPairing()));
        if (vf::active()) {
            WiFi.setSleep(false);
        }
        if (!vf::isPairing()) {
            setupOTA();
        }
    } else if (ev == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
        Serial.println("[WiFi] Disconnected");
    }
}

}  // namespace

void setup() {
    auto cfg = M5.config();
    cfg.internal_spk = false;   // No audio needed -> save power & boot time
    cfg.internal_mic = false;
    cfg.internal_imu = true;    // BMI270 for waist-level multi-axis electronic level
    cfg.internal_rtc = false;
    cfg.output_power = false;   // No external joystick HAT attached
    M5.begin(cfg);
    M5.Power.setExtOutput(false);

    M5.Display.setRotation(0);
    M5.Display.setSwapBytes(true);
    setCpuFrequencyMhz(240);

    Serial.begin(115200);
    Serial.println("\n[VF] FilmBox StickS3 Direct Viewfinder booting...");

    pinMode(kBtnKey1, INPUT_PULLUP);
    pinMode(kBtnKey2, INPUT_PULLUP);
    const bool holdPairAtBoot = !digitalRead(kBtnKey2);

    Preferences prefs;
    if (prefs.begin("net_cfg", false)) {
        vf::load(prefs);
        prefs.end();
    }

    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(false);
    WiFi.onEvent(onWiFiEvent);

    // Boot directly into viewfinder (or wireless pairing if unpaired / KEY2 held at boot).
    vf::start(holdPairAtBoot);
}

void loop() {
    serviceWifiEvents();
    if (otaReady && !vf::isPairing() && WiFi.status() == WL_CONNECTED) {
        ArduinoOTA.handle();
    }
    vf::poll();
    delay(5);
}
