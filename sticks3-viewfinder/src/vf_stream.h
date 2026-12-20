#pragma once
#include <Preferences.h>
#include <stdint.h>

namespace vf {

// Load saved paired camera AP (`fb_direct`), IMU calibration, brightness & FPS from NVS (`net_cfg`).
void load(Preferences &prefs);

// Start or resume the direct-only viewfinder (if forcePairing or unpaired, starts wireless pairing).
void start(bool forcePairing = false);

// Cooperatively stop worker & shutter tasks and wait until SPI DMA is completely idle.
void stopBlocking(uint32_t timeoutMs = 3000);

bool active();
bool isPairing();
bool hasDirectPair();

// Main Arduino loop tick: keys (KEY1/KEY2 + combo re-pair), IMU, battery, serial CLI, idle power-off.
void poll();

// Draw a horizontal (240x135) status screen directly when the viewfinder worker is stopped.
void drawStatusScreen(const char *title, const char *subtitle = nullptr, int progressPct = -1);

}  // namespace vf
