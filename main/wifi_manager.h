/*
 * WiFi Manager for Arctic Simulator
 *
 * Supports two modes:
 *   1. Station (STA) — connects to a known network using credentials
 *      stored in NVS (set via the captive portal or menuconfig).
 *   2. Provisioning (SoftAP) — creates an open access point with a
 *      captive portal so the user can pick a network and enter a
 *      password from any phone or laptop browser.
 *
 * Boot flow:
 *   - If NVS has stored credentials → try STA.
 *   - If STA fails or no creds → start SoftAP provisioning.
 *   - On successful provisioning → save creds to NVS, reboot.
 *   - A long button press (>3 s) can reset stored creds.
 */
#pragma once

#include "esp_err.h"
#include <stdint.h>

namespace wifi {

/// Current WiFi operating mode.
enum class Mode {
    IDLE,           // Not started yet
    CONNECTING,     // Attempting STA connection
    CONNECTED,      // STA connected, IP acquired
    PROVISIONING,   // SoftAP captive portal active
};

/// Initialize WiFi subsystem:
///   1. Check NVS for stored SSID/password.
///   2. If found, attempt STA connection (blocking, with timeout).
///   3. If STA fails or no creds exist, start SoftAP provisioning.
/// Returns ESP_OK when STA connected, ESP_ERR_NOT_FINISHED when
/// provisioning is active (caller should start the API server anyway).
esp_err_t init();

/// Current mode.
Mode getMode();

/// True when STA is connected and has an IP.
bool isConnected();

/// STA IP address ("0.0.0.0" when not connected), copied out so the
/// caller never reads a buffer the Wi-Fi task is rewriting.
struct IpAddress { char str[16]; };
IpAddress getIPAddress();

/// SoftAP SSID (only meaningful when provisioning).
const char* getAPName();

/// mDNS hostname (e.g. "arctic-sim-a1b2c3").
const char* getHostname();

/// STA link health, for /api/status.
struct Stats {
    bool     connected;
    int      rssi;                   // dBm; live when connected, else last
    uint32_t disconnects;            // since boot
    uint32_t reconnect_attempts;     // backoff attempts since boot
    int      last_disconnect_reason; // wifi_err_reason_t, 0 = none
    uint32_t offline_s;              // seconds without an IP, 0 when online
};
Stats getStats();

/// Erase stored WiFi credentials from NVS.  The caller should reboot
/// afterward so the device re-enters provisioning mode.
esp_err_t eraseCredentials();

}  // namespace wifi
