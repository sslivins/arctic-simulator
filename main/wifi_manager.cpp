/*
 * WiFi Manager — Implementation
 *
 * Flow:
 *   1. Load credentials from NVS namespace "wifi_creds".
 *      If NVS is empty, check Kconfig defaults (menuconfig).
 *   2. If we have an SSID → try STA mode (sup::kBootRetries attempts).
 *   3. If STA fails or no SSID → start SoftAP + captive portal.
 *   4. Captive portal serves a scan-results page at 192.168.4.1.
 *      DNS redirects all queries to the portal (captive-portal UX).
 *   5. On form submit → save creds to NVS → reboot.
 *
 * Once STA has had an IP, a drop is never final: reconnect with
 * exponential backoff from an esp_timer, and restart the chip if there has
 * been no IP for 5 minutes (at most sup::kMaxNoIpRestarts times in a row,
 * then keep retrying in-process). Credentials that have produced an IP are marked
 * verified in NVS (with a hash of the SSID + password, so changed
 * credentials are not); a boot with verified credentials retries STA
 * forever and never opens the portal. The decisions live in
 * wifi_supervisor.h and run on one task (see "STA supervisor task").
 */
#include "wifi_manager.h"
#include "wifi_supervisor.h"
#include "esp_attr.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_netif.h"
#include "esp_mac.h"
#include "mdns.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_http_server.h"
#include "dns_server.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include <atomic>
#include <string.h>
#include <stdio.h>

static const char* TAG = "wifi";

// ── Event bits ─────────────────────────────────────────────────────────
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1
#define WIFI_PORTAL_BIT    BIT2
#define STA_TIMEOUT_MS     20000

// ── NVS keys ───────────────────────────────────────────────────────────
static const char* NVS_NAMESPACE = "wifi_creds";
static const char* NVS_KEY_SSID  = "ssid";
static const char* NVS_KEY_PASS  = "pass";
static const char* NVS_KEY_OK    = "okh";  // credHash of creds that produced an IP
static const char* NVS_KEY_OK_V1 = "ok";   // older unbound flag; erased

// ── Embedded captive-portal page ───────────────────────────────────────
extern const uint8_t portal_html_gz_start[] asm("_binary_portal_html_gz_start");
extern const uint8_t portal_html_gz_end[]   asm("_binary_portal_html_gz_end");

namespace wifi {

// ============================================================================
// State
// ============================================================================

static EventGroupHandle_t s_event_group = nullptr;
static char s_ap_name[33] = "ArcticSim";
static char s_hostname[64] = "";  // resolved mDNS hostname

static esp_netif_t* s_sta_netif = nullptr;
static esp_netif_t* s_ap_netif  = nullptr;
static httpd_handle_t s_portal_server = nullptr;

// Scan results cached for the portal API
static wifi_ap_record_t s_scan_results[20];
static uint16_t s_scan_count = 0;

// ── STA supervisor (wifi_supervisor.h) ─────────────────────────────────
// Every connect / reconnect / restart decision is made on the supervisor
// task, one event at a time; the Wi-Fi event handler and the timers only
// post to its queue.
struct Msg {
    sup::Event ev;
    uint32_t   ip;    // GotIp: esp_ip4_addr_t.addr
    int8_t     rssi;  // Disconnected: RSSI from the event
};
static QueueHandle_t      s_queue = nullptr;
static sup::Supervisor*   s_sup   = nullptr;   // supervisor task only
// One reconnect timer, created in init() and re-armed by the supervisor
// task; s_timer_gen is the generation of the current arming. A callback
// that races a re-arm may post the new generation early: the supervisor
// also checks the due time, so that expiry is ignored and the real one
// (still armed) counts.
static esp_timer_handle_t s_reconnect_timer = nullptr;
static std::atomic<uint32_t> s_timer_gen{0};
static uint32_t           s_cred_hash = 0;      // credHash of the creds in use
static bool               s_verified = false;  // ...which have produced an IP
static constexpr uint64_t WD_PERIOD_US = 10ULL * 1000 * 1000;

// Consecutive no-IP watchdog restarts (sup::kMaxNoIpRestarts caps them).
// Kept in RTC memory, which survives esp_restart() but not a power-on or
// USB/chip reset. Read and cleared at boot, set only just before a
// watchdog restart, so any other reset starts a new chain.
struct RestartChain { uint32_t magic; uint32_t count; };
static RTC_NOINIT_ATTR RestartChain s_restart_chain;
static constexpr uint32_t kRestartChainMagic = 0x57A11D06u;

static uint32_t takeRestartChain() {
    uint32_t n = 0;
    if (esp_reset_reason() == ESP_RST_SW &&
        s_restart_chain.magic == kRestartChainMagic &&
        s_restart_chain.count <= sup::kMaxNoIpRestarts) {
        n = s_restart_chain.count;
    }
    s_restart_chain.magic = 0;
    s_restart_chain.count = 0;
    return n;
}

// What other tasks (display, HTTP, main) may read; written only by the
// supervisor task (and startProvisioning), always under s_lock.
struct Snapshot {
    Mode     mode;
    bool     connected;
    int64_t  offline_since_us;
    uint32_t disconnects;
    uint32_t reconnect_attempts;
    int      last_reason;
    int      rssi;
    char     ip[16];
};
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static Snapshot s_snap = { Mode::IDLE, false, 0, 0, 0, 0, 0, "0.0.0.0" };

static int currentRssi() {
    wifi_ap_record_t ap = {};
    return esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
}

static bool isAssociated() {
    wifi_ap_record_t ap = {};
    return esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
}

static void post(const Msg& m, TickType_t wait) {
    if (xQueueSend(s_queue, &m, wait) != pdTRUE) {
        ESP_LOGE(TAG, "Wi-Fi supervisor queue full; dropped event %d",
                 (int)m.ev.type);
    }
}

static void post(sup::Ev type, TickType_t wait) {
    Msg m = {};
    m.ev.type = type;
    post(m, wait);
}

// ============================================================================
// NVS helpers
// ============================================================================

static bool loadCredentials(char* ssid, size_t ssid_len,
                            char* pass, size_t pass_len) {
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return false;

    bool ok = true;
    size_t len = ssid_len;
    if (nvs_get_str(h, NVS_KEY_SSID, ssid, &len) != ESP_OK) ok = false;
    len = pass_len;
    if (ok && nvs_get_str(h, NVS_KEY_PASS, pass, &len) != ESP_OK) {
        // Password is optional for open networks
        pass[0] = '\0';
    }
    nvs_close(h);
    return ok && ssid[0] != '\0';
}

static esp_err_t saveCredentials(const char* ssid, const char* pass) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;

    err = nvs_set_str(h, NVS_KEY_SSID, ssid);
    if (err == ESP_OK) err = nvs_set_str(h, NVS_KEY_PASS, pass ? pass : "");
    if (err == ESP_OK) {
        // New creds are unproven (the hash would also no longer match).
        esp_err_t e = nvs_erase_key(h, NVS_KEY_OK);
        if (e == ESP_ERR_NVS_NOT_FOUND) e = ESP_OK;
        err = e;
    }
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

static bool loadVerified(uint32_t cred_hash) {
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return false;
    uint32_t stored = 0;
    const bool found = nvs_get_u32(h, NVS_KEY_OK, &stored) == ESP_OK;
    nvs_close(h);
    return found && stored == cred_hash;
}

static void setVerified() {
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_u32(h, NVS_KEY_OK, s_cred_hash);
        nvs_erase_key(h, NVS_KEY_OK_V1);  // best effort; usually absent
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err == ESP_OK) {
        s_verified = true;
        ESP_LOGI(TAG, "Credentials verified");
    } else {
        ESP_LOGW(TAG, "Could not mark credentials verified: %s",
                 esp_err_to_name(err));
    }
}

// ============================================================================
// STA supervisor task
// ============================================================================

static void reconnectTimerCb(void*) {
    Msg m = {};
    m.ev.type = sup::Ev::ReconnectDue;
    m.ev.gen = s_timer_gen.load();
    post(m, pdMS_TO_TICKS(50));
}

static void disarmReconnect() {
    esp_timer_stop(s_reconnect_timer);  // ESP_ERR_INVALID_STATE if not armed
}

static void armReconnect(uint32_t gen, uint32_t delay_ms) {
    disarmReconnect();
    s_timer_gen.store(gen);
    const esp_err_t err =
        esp_timer_start_once(s_reconnect_timer, (uint64_t)delay_ms * 1000);
    if (err != ESP_OK) {
        // Not expected for a stopped, valid timer. Don't spin on it: the
        // supervisor task's watchdog tick starts the retry once it is
        // overdue (sup::kRetryOverdueUs).
        ESP_LOGE(TAG, "Reconnect timer failed (%s); the watchdog tick will "
                      "retry", esp_err_to_name(err));
    }
}

static void publish() {
    const sup::Supervisor& s = *s_sup;
    taskENTER_CRITICAL(&s_lock);
    if (s.phase() != sup::Phase::Portal) {
        s_snap.mode = s.connected() ? Mode::CONNECTED : Mode::CONNECTING;
    }
    s_snap.connected          = s.connected();
    s_snap.offline_since_us   = s.offlineSinceUs();
    s_snap.disconnects        = s.disconnects();
    s_snap.reconnect_attempts = s.reconnectAttempts();
    s_snap.last_reason        = s.lastReason();
    if (!s.connected()) strcpy(s_snap.ip, "0.0.0.0");
    taskEXIT_CRITICAL(&s_lock);
}

// Feed one event to the supervisor and carry out what it decides.
// Supervisor task only. Returns true when carrying it out failed
// synchronously and `m` now holds the follow-up event (ConnectFailed) to
// process next — a loop in the caller, not recursion. Bounded: in Runtime
// a ConnectFailed only arms the timer; in Boot it retries at most
// sup::kBootRetries times.
static bool process(Msg& m) {
    m.ev.now_us = esp_timer_get_time();
    if (m.ev.type == sup::Ev::LostIp) m.ev.associated = isAssociated();
    const sup::Phase before = s_sup->phase();
    const sup::Actions a = s_sup->handle(m.ev);

    if (a.ignored) {
        ESP_LOGD(TAG, "Ignored event %d (phase %d)", (int)m.ev.type, (int)before);
        return false;
    }
    if (m.ev.type == sup::Ev::Disconnected) {
        if (before == sup::Phase::Runtime) {
            ESP_LOGW(TAG, "Disconnected (reason %d, RSSI %d dBm)",
                     (int)m.ev.reason, (int)m.rssi);
        } else {
            ESP_LOGI(TAG, "Connect failed (reason %d)", (int)m.ev.reason);
        }
    } else if (m.ev.type == sup::Ev::LostIp) {
        ESP_LOGW(TAG, "Lost IP address%s", a.disconnect
                 ? " while associated — reassociating" : "");
    } else if (a.stalled) {
        ESP_LOGW(TAG, "Connect attempt got no IP in %ld s — ending it",
                 (long)(sup::kConnectTimeoutUs / 1000000));
    } else if (a.overdue) {
        ESP_LOGW(TAG, "Reconnect timer expiry missing — retrying now");
    }
    if (a.cancel_timer) disarmReconnect();

    if (a.got_ip) {
        char ip[16];
        esp_ip4_addr_t addr = { .addr = m.ip };
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&addr));
        const int rssi = currentRssi();
        taskENTER_CRITICAL(&s_lock);
        strcpy(s_snap.ip, ip);
        s_snap.rssi = rssi;
        taskEXIT_CRITICAL(&s_lock);
        if (a.reconnected) {
            ESP_LOGI(TAG, "Reconnected — IP: %s, RSSI %d dBm, %lu attempt(s), "
                     "%ld s offline", ip, rssi, (unsigned long)a.attempts_used,
                     (long)(a.offline_us / 1000000));
        } else {
            ESP_LOGI(TAG, "Connected — IP: %s, RSSI %d dBm", ip, rssi);
        }
        if (!s_verified) setVerified();
    }
    publish();
    if (a.got_ip) xEventGroupSetBits(s_event_group, WIFI_CONNECTED_BIT);

    bool follow_up = false;
    if (a.connect) {
        if (m.ev.type == sup::Ev::ReconnectDue || a.overdue) {
            ESP_LOGI(TAG, "Reconnecting (attempt %lu)",
                     (unsigned long)s_sup->reconnectAttempts());
        } else if (a.attempt) {
            ESP_LOGI(TAG, "Reconnecting… attempt %lu/%lu",
                     (unsigned long)a.attempt, (unsigned long)sup::kBootRetries);
        }
        const esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK) {
            // No disconnect event will follow; let the supervisor retry.
            ESP_LOGW(TAG, "esp_wifi_connect: %s", esp_err_to_name(err));
            follow_up = true;
        }
    }
    if (a.disconnect) {
        const esp_err_t err = esp_wifi_disconnect();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "esp_wifi_disconnect: %s", esp_err_to_name(err));
            follow_up = true;
        }
    }
    if (a.schedule) {
        ESP_LOGW(TAG, "Reconnect attempt %lu in %lu s (last disconnect reason %d)",
                 (unsigned long)a.attempt, (unsigned long)(a.delay_ms / 1000),
                 (int)s_sup->lastReason());
        armReconnect(a.gen, a.delay_ms);
    }
    if (a.fail) {
        ESP_LOGW(TAG, "STA connection failed after %lu attempts",
                 (unsigned long)sup::kBootRetries);
        xEventGroupSetBits(s_event_group, WIFI_FAIL_BIT);
    }
    if (a.portal) xEventGroupSetBits(s_event_group, WIFI_PORTAL_BIT);
    if (m.ev.type == sup::Ev::BootGiveUp && !a.portal) {
        xEventGroupSetBits(s_event_group, WIFI_CONNECTED_BIT);  // GOT_IP won
    }
    if (a.restart_capped) {
        ESP_LOGE(TAG, "No IP after %lu restarts in a row — no more restarts; "
                      "still retrying every %lu s",
                 (unsigned long)sup::kMaxNoIpRestarts,
                 (unsigned long)(backoff::kMaxDelayMs / 1000));
    }
    if (a.restart) {
        const uint32_t n = s_sup->priorRestarts() + 1;
        ESP_LOGE(TAG, "No IP for %ld s (%lu reconnect attempts) — restarting "
                      "(%lu/%lu)",
                 (long)((m.ev.now_us - s_sup->offlineSinceUs()) / 1000000),
                 (unsigned long)s_sup->reconnectAttempts(),
                 (unsigned long)n, (unsigned long)sup::kMaxNoIpRestarts);
        s_restart_chain.count = n;
        s_restart_chain.magic = kRestartChainMagic;
        esp_restart();
    }
    if (follow_up) {
        m = {};
        m.ev.type = sup::Ev::ConnectFailed;
    }
    return follow_up;
}

// Events from the queue, plus a watchdog tick every WD_PERIOD_US generated
// here (not by a timer, so it can't be dropped): it restarts after the no-IP
// window, ends stalled connects and starts overdue retries.
static void supervisorTask(void*) {
    Msg m;
    int64_t next_tick = esp_timer_get_time() + (int64_t)WD_PERIOD_US;
    for (;;) {
        const int64_t now = esp_timer_get_time();
        const TickType_t wait = now >= next_tick ? 0
            : pdMS_TO_TICKS((uint32_t)((next_tick - now) / 1000)) + 1;
        if (xQueueReceive(s_queue, &m, wait) == pdTRUE) {
            while (process(m)) {}
        }
        if (esp_timer_get_time() >= next_tick) {
            next_tick = esp_timer_get_time() + (int64_t)WD_PERIOD_US;
            Msg t = {};
            t.ev.type = sup::Ev::WatchdogTick;
            while (process(t)) {}
        }
    }
}

// Runs on the default event loop task: translate and hand over, nothing else.
static void onWifiEvent(void* arg, esp_event_base_t base, int32_t id,
                        void* data) {
    Msg m = {};
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        m.ev.type = sup::Ev::StaStart;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        auto* ev = (wifi_event_sta_disconnected_t*)data;
        m.ev.type = sup::Ev::Disconnected;
        m.ev.reason = ev ? ev->reason : 0;
        m.rssi = ev ? ev->rssi : 0;
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        m.ev.type = sup::Ev::GotIp;
        m.ip = ((ip_event_got_ip_t*)data)->ip_info.ip.addr;
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        m.ev.type = sup::Ev::LostIp;
    } else {
        return;
    }
    post(m, pdMS_TO_TICKS(100));
}

// ============================================================================
// Start mDNS (called after STA connects)
// ============================================================================

static void startMDNS() {
    if (mdns_init() != ESP_OK) return;

    const char* base = CONFIG_SIMULATOR_MDNS_HOSTNAME;
    char candidate[64];
    esp_ip4_addr_t addr;

    // Try the base name first, then base-2, base-3, …
    for (int i = 1; i <= 9; i++) {
        if (i == 1)
            snprintf(candidate, sizeof(candidate), "%s", base);
        else
            snprintf(candidate, sizeof(candidate), "%s-%d", base, i);

        // Probe the network — short timeout (250 ms)
        esp_err_t err = mdns_query_a(candidate, 250, &addr);
        if (err == ESP_ERR_NOT_FOUND) {
            // Nobody answered → name is available
            break;
        }
        ESP_LOGI(TAG, "mDNS: %s.local already taken, trying next", candidate);
    }

    mdns_hostname_set(candidate);
    strncpy(s_hostname, candidate, sizeof(s_hostname) - 1);
    mdns_instance_name_set("Arctic Heat Pump Simulator");
    mdns_service_add(nullptr, "_http", "_tcp", 80, nullptr, 0);
    ESP_LOGI(TAG, "mDNS: %s.local", candidate);
}

// ============================================================================
// STA mode — attempt connection with stored credentials
// ============================================================================

static bool trySTA(const char* ssid, const char* pass, bool wait_forever) {
    ESP_LOGI(TAG, "Trying STA → '%s'", ssid);

    if (!s_sta_netif) s_sta_netif = esp_netif_create_default_wifi_sta();

    wifi_config_t cfg = {};
    strncpy((char*)cfg.sta.ssid, ssid, sizeof(cfg.sta.ssid) - 1);
    if (pass && pass[0])
        strncpy((char*)cfg.sta.password, pass, sizeof(cfg.sta.password) - 1);
    cfg.sta.threshold.authmode = (pass && pass[0]) ? WIFI_AUTH_WPA2_PSK
                                                    : WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    // Runtime phase (credentials that have worked before, see bootPhase):
    // wait however long it takes — the supervisor keeps reconnecting and
    // restarts after 5 min without an IP (up to sup::kMaxNoIpRestarts in a
    // row), rather than opening the portal
    // because the AP happens to be down.
    const TickType_t wait = wait_forever ? portMAX_DELAY
                                         : pdMS_TO_TICKS(STA_TIMEOUT_MS);
    EventBits_t bits = xEventGroupWaitBits(s_event_group,
        WIFI_CONNECTED_BIT | WIFI_FAIL_BIT, pdFALSE, pdFALSE, wait);

    if (!(bits & WIFI_CONNECTED_BIT)) {
        // Hand the radio to the portal through the supervisor, so an IP
        // that arrives meanwhile is either taken (we stay on STA) or
        // ignored from here on — never both.
        post(sup::Ev::BootGiveUp, portMAX_DELAY);
        bits = xEventGroupWaitBits(s_event_group,
            WIFI_CONNECTED_BIT | WIFI_PORTAL_BIT, pdFALSE, pdFALSE,
            portMAX_DELAY);
    }
    if (bits & WIFI_CONNECTED_BIT) {
        startMDNS();
        return true;
    }

    // Stop STA so we can switch to AP
    esp_wifi_stop();
    return false;
}

// ============================================================================
// Captive-portal HTTP handlers
// ============================================================================

static esp_err_t handlePortalPage(httpd_req_t* req) {
    size_t len = (size_t)(portal_html_gz_end - portal_html_gz_start);
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_send(req, (const char*)portal_html_gz_start, len);
    return ESP_OK;
}

// Android / iOS captive-portal detection endpoints — redirect to portal
static esp_err_t handleCaptiveRedirect(httpd_req_t* req) {
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_send(req, nullptr, 0);
    return ESP_OK;
}

// GET /api/scan — trigger or return cached scan results
static esp_err_t handleScan(httpd_req_t* req) {
    // Start a fresh scan
    wifi_scan_config_t scan_cfg = {};
    scan_cfg.show_hidden = false;
    esp_wifi_scan_start(&scan_cfg, true);  // blocking
    s_scan_count = 20;
    esp_wifi_scan_get_ap_records(&s_scan_count, s_scan_results);

    cJSON* arr = cJSON_CreateArray();
    for (int i = 0; i < s_scan_count; i++) {
        cJSON* obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "ssid", (char*)s_scan_results[i].ssid);
        cJSON_AddNumberToObject(obj, "rssi", s_scan_results[i].rssi);
        cJSON_AddNumberToObject(obj, "auth", s_scan_results[i].authmode);
        cJSON_AddItemToArray(arr, obj);
    }

    char* str = cJSON_PrintUnformatted(arr);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_sendstr(req, str);
    free(str);
    cJSON_Delete(arr);
    return ESP_OK;
}

// POST /api/connect — { "ssid": "...", "pass": "..." }
static esp_err_t handleConnect(httpd_req_t* req) {
    char buf[256] = {};
    int len = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (len <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty body");
        return ESP_FAIL;
    }

    cJSON* json = cJSON_Parse(buf);
    if (!json) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }

    cJSON* jssid = cJSON_GetObjectItem(json, "ssid");
    cJSON* jpass = cJSON_GetObjectItem(json, "pass");
    if (!jssid || !cJSON_IsString(jssid) || strlen(jssid->valuestring) == 0) {
        cJSON_Delete(json);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing ssid");
        return ESP_FAIL;
    }

    const char* ssid = jssid->valuestring;
    const char* pass = (jpass && cJSON_IsString(jpass)) ? jpass->valuestring : "";

    ESP_LOGI(TAG, "Portal: saving creds for '%s' and rebooting", ssid);
    const esp_err_t err = saveCredentials(ssid, pass);
    cJSON_Delete(json);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Portal: could not save credentials: %s",
                 esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "Could not save credentials");
        return ESP_FAIL;
    }

    // Respond before rebooting
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"saved\",\"message\":\"Rebooting…\"}");

    // Give the response time to flush, then reboot
    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
    return ESP_OK;  // unreachable
}

// ============================================================================
// SoftAP provisioning mode
// ============================================================================

static void startProvisioning() {
    taskENTER_CRITICAL(&s_lock);
    s_snap.mode = Mode::PROVISIONING;
    taskEXIT_CRITICAL(&s_lock);

    // Build AP name with last 4 hex digits of MAC
    {
        uint8_t mac[6];
        esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
        snprintf(s_ap_name, sizeof(s_ap_name), "ArcticSim-%02X%02X",
                 mac[4], mac[5]);
    }

    ESP_LOGI(TAG, "Starting SoftAP: %s", s_ap_name);

    if (!s_ap_netif) s_ap_netif = esp_netif_create_default_wifi_ap();

    wifi_config_t ap_cfg = {};
    strncpy((char*)ap_cfg.ap.ssid, s_ap_name, sizeof(ap_cfg.ap.ssid) - 1);
    ap_cfg.ap.ssid_len       = (uint8_t)strlen(s_ap_name);
    ap_cfg.ap.channel        = 1;
    ap_cfg.ap.max_connection = 4;
    ap_cfg.ap.authmode       = WIFI_AUTH_OPEN;

    // Use APSTA so we can scan while serving the portal
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    // Start DNS server that redirects everything to 192.168.4.1
    start_dns_server();

    // Start captive-portal HTTP server
    httpd_config_t http_cfg = HTTPD_DEFAULT_CONFIG();
    http_cfg.max_uri_handlers = 10;
    http_cfg.stack_size = 8192;
    http_cfg.uri_match_fn = httpd_uri_match_wildcard;

    if (httpd_start(&s_portal_server, &http_cfg) == ESP_OK) {
        // Portal page
        httpd_uri_t portal = { "/", HTTP_GET, handlePortalPage, nullptr };
        httpd_register_uri_handler(s_portal_server, &portal);

        // WiFi scan API
        httpd_uri_t scan = { "/api/scan", HTTP_GET, handleScan, nullptr };
        httpd_register_uri_handler(s_portal_server, &scan);

        // Connect API
        httpd_uri_t conn = { "/api/connect", HTTP_POST, handleConnect, nullptr };
        httpd_register_uri_handler(s_portal_server, &conn);

        // Captive portal detection endpoints
        static const char* redir_paths[] = {
            "/generate_204",         // Android
            "/gen_204",              // Android
            "/hotspot-detect.html",  // Apple
            "/library/test/success.html",  // Apple
            "/connecttest.txt",      // Windows
            "/redirect",             // Windows
            "/ncsi.txt",             // Windows
        };
        for (auto* p : redir_paths) {
            httpd_uri_t r = { p, HTTP_GET, handleCaptiveRedirect, nullptr };
            httpd_register_uri_handler(s_portal_server, &r);
        }

        // Catch-all for any other path → redirect to portal
        httpd_uri_t catchall = { "/*", HTTP_GET, handleCaptiveRedirect, nullptr };
        httpd_register_uri_handler(s_portal_server, &catchall);

        ESP_LOGI(TAG, "Captive portal running at http://192.168.4.1/");
    }
}

// ============================================================================
// Public API
// ============================================================================

esp_err_t init() {
    s_event_group = xEventGroupCreate();
    if (!s_event_group) {
        ESP_LOGE(TAG, "Out of memory creating the Wi-Fi event group");
        return ESP_ERR_NO_MEM;
    }

    // Try loading credentials from NVS
    char ssid[33] = {};
    char pass[65] = {};
    bool have_creds = loadCredentials(ssid, sizeof(ssid), pass, sizeof(pass));

    // Fall back to Kconfig defaults if NVS is empty
    if (!have_creds) {
        const char* kc_ssid = CONFIG_SIMULATOR_WIFI_SSID;
        if (kc_ssid[0] != '\0') {
            strncpy(ssid, kc_ssid, sizeof(ssid) - 1);
            strncpy(pass, CONFIG_SIMULATOR_WIFI_PASSWORD, sizeof(pass) - 1);
            have_creds = true;
            ESP_LOGI(TAG, "Using Kconfig WiFi credentials");
        }
    }
    s_cred_hash = have_creds ? sup::credHash(ssid, pass) : 0;
    s_verified = have_creds && loadVerified(s_cred_hash);

    const sup::Phase phase = sup::bootPhase(have_creds, s_verified);
    const uint32_t prior_restarts = takeRestartChain();
    if (phase == sup::Phase::Runtime) {
        ESP_LOGI(TAG, "Credentials have worked before — retrying STA until it "
                      "connects (restarting after %ld min without an IP, "
                      "%lu/%lu restarts used)",
                 (long)(backoff::kNoIpRestartUs / 60000000),
                 (unsigned long)prior_restarts,
                 (unsigned long)sup::kMaxNoIpRestarts);
    }

    // The supervisor and its task exist before any Wi-Fi event can fire.
    static sup::Supervisor supervisor(phase, esp_timer_get_time(),
                                      prior_restarts);
    s_sup = &supervisor;
    s_queue = xQueueCreate(32, sizeof(Msg));
    if (!s_queue) {
        ESP_LOGE(TAG, "Out of memory creating the Wi-Fi supervisor queue");
        return ESP_ERR_NO_MEM;
    }
    const esp_timer_create_args_t rc_args = {
        .callback = &reconnectTimerCb, .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK, .name = "wifi_reconnect",
        .skip_unhandled_events = true,
    };
    const esp_err_t err = esp_timer_create(&rc_args, &s_reconnect_timer);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not create the Wi-Fi reconnect timer: %s",
                 esp_err_to_name(err));
        return err;
    }
    const BaseType_t task_ok =
        xTaskCreate(supervisorTask, "wifi_sup", 4096, nullptr, 5, nullptr);
    if (task_ok != pdPASS) {
        ESP_LOGE(TAG, "Out of memory creating the Wi-Fi supervisor task");
        return ESP_ERR_NO_MEM;
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &onWifiEvent, nullptr, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &onWifiEvent, nullptr, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_LOST_IP, &onWifiEvent, nullptr, nullptr));

    if (have_creds) {
        if (trySTA(ssid, pass, phase == sup::Phase::Runtime)) {
            return ESP_OK;
        }
        ESP_LOGW(TAG, "STA failed — falling back to provisioning");
    } else {
        ESP_LOGI(TAG, "No WiFi credentials — starting provisioning");
    }

    startProvisioning();
    return ESP_ERR_NOT_FINISHED;  // provisioning active
}

Mode getMode() {
    taskENTER_CRITICAL(&s_lock);
    const Mode m = s_snap.mode;
    taskEXIT_CRITICAL(&s_lock);
    return m;
}

bool isConnected() {
    taskENTER_CRITICAL(&s_lock);
    const bool c = s_snap.connected;
    taskEXIT_CRITICAL(&s_lock);
    return c;
}

IpAddress getIPAddress() {
    IpAddress out;
    taskENTER_CRITICAL(&s_lock);
    memcpy(out.str, s_snap.ip, sizeof(out.str));
    taskEXIT_CRITICAL(&s_lock);
    return out;
}

const char* getAPName()     { return s_ap_name; }
const char* getHostname()   { return s_hostname; }

Stats getStats() {
    Stats st = {};
    taskENTER_CRITICAL(&s_lock);
    const int64_t since = s_snap.offline_since_us;
    st.connected              = s_snap.connected;
    st.disconnects            = s_snap.disconnects;
    st.reconnect_attempts     = s_snap.reconnect_attempts;
    st.last_disconnect_reason = s_snap.last_reason;
    st.rssi                   = s_snap.rssi;
    taskEXIT_CRITICAL(&s_lock);
    if (st.connected) {
        const int live = currentRssi();
        if (live != 0) st.rssi = live;
    }
    // connected and offline_s come from the same snapshot: offline_since is
    // 0 exactly when connected.
    st.offline_s = since > 0
        ? (uint32_t)((esp_timer_get_time() - since) / 1000000) : 0;
    return st;
}

esp_err_t eraseCredentials() {
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    nvs_erase_all(h);
    err = nvs_commit(h);
    nvs_close(h);
    ESP_LOGI(TAG, "WiFi credentials erased");
    return err;
}

}  // namespace wifi
