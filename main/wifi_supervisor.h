/*
 * Wi-Fi STA supervisor — the single owner of connect / reconnect / restart
 * decisions. Pure logic, no ESP-IDF dependencies, so the native tests can
 * drive every transition (tests/test_wifi_supervisor.cpp).
 *
 * wifi_manager.cpp feeds it events from one task, in order (driver events,
 * reconnect-timer expiry, watchdog ticks, the boot wait giving up), and
 * carries out the Actions it returns. Because only that task touches the
 * state, a reconnect timer that fires just after GOT_IP, or a watchdog
 * tick queued behind GOT_IP, is judged against the up-to-date state: the
 * timer carries a generation number and stale ones are dropped.
 */
#pragma once

#include "wifi_backoff.h"

#include <stdint.h>

namespace wifi {
namespace sup {

/// Boot: never had an IP with these credentials — a few quick tries, then
///       the portal. Runtime: keep reconnecting forever (backoff + no-IP
///       restart). Portal: provisioning owns the radio; STA/IP events are
///       ignored.
enum class Phase : uint8_t { Boot, Runtime, Portal };

/// Quick connect attempts in the Boot phase before giving up.
constexpr uint32_t kBootRetries = 5;

/// Consecutive no-IP watchdog restarts (no IP in between) after which a
/// boot with verified credentials offers the portal again (~30 min), so
/// a changed AP password can still be fixed without a USB cable.
constexpr uint32_t kMaxNoIpRestarts = 6;

/// Portal lifetime when the saved credentials have worked before; then
/// restart and retry STA (the AP may simply have been down).
constexpr int64_t kPortalTimeoutUs = 10LL * 60 * 1000 * 1000;

/// Phase to start in.
///   have_creds:   an SSID is stored (NVS or Kconfig).
///   verified:     these credentials have produced an IP before.
///   wd_restarts:  consecutive no-IP watchdog restarts before this boot.
constexpr Phase bootPhase(bool have_creds, bool verified,
                          uint32_t wd_restarts) {
    return !have_creds                                  ? Phase::Portal
         : (verified && wd_restarts < kMaxNoIpRestarts) ? Phase::Runtime
                                                        : Phase::Boot;
}

enum class Ev : uint8_t {
    StaStart,       // WIFI_EVENT_STA_START
    Disconnected,   // WIFI_EVENT_STA_DISCONNECTED (reason)
    GotIp,          // IP_EVENT_STA_GOT_IP
    LostIp,         // IP_EVENT_STA_LOST_IP (associated = still associated)
    ConnectFailed,  // esp_wifi_connect()/esp_wifi_disconnect() returned an error
    ReconnectDue,   // reconnect timer fired (gen = generation it was armed with)
    WatchdogTick,   // periodic no-IP check
    BootGiveUp,     // the boot wait ended without an IP: switch to the portal
};

struct Event {
    Ev       type;
    int64_t  now_us     = 0;
    int32_t  reason     = 0;
    uint32_t gen        = 0;
    bool     associated = false;
};

struct Actions {
    bool     connect       = false;  // esp_wifi_connect()
    bool     disconnect    = false;  // esp_wifi_disconnect()
    bool     cancel_timer  = false;  // stop the reconnect timer
    bool     schedule      = false;  // (re)arm the reconnect timer:
    uint32_t delay_ms      = 0;      //   after delay_ms,
    uint32_t gen           = 0;      //   carrying gen
    uint32_t attempt       = 0;      //   1-based, for the log
    bool     fail          = false;  // Boot retries exhausted
    bool     got_ip        = false;  // first IP or a reconnect
    bool     reconnected   = false;  //   ...after a runtime drop
    int64_t  offline_us    = 0;      //   ...after this long offline
    uint32_t attempts_used = 0;      //   ...and this many timer attempts
    bool     restart       = false;  // no IP for kNoIpRestartUs
    bool     portal        = false;  // BootGiveUp: entered the portal
    bool     ignored       = false;  // stale or out-of-phase event
};

class Supervisor {
public:
    Supervisor(Phase start, int64_t now_us) : phase_(start) {
        // Runtime from the first instant (verified creds or after a watchdog
        // restart): we are offline until the first IP.
        if (start == Phase::Runtime) offline_since_us_ = now_us > 0 ? now_us : 1;
    }

    Actions handle(const Event& e) {
        Actions a;
        if (phase_ == Phase::Portal && e.type != Ev::BootGiveUp &&
            e.type != Ev::WatchdogTick) {
            a.ignored = true;  // provisioning owns the radio now
            return a;
        }
        switch (e.type) {
        case Ev::StaStart:
            a.connect = true;
            break;

        case Ev::Disconnected:
            connected_ = false;
            ++disconnects_;
            last_reason_ = e.reason;
            markOffline(e.now_us);
            retryOrFail(a);
            break;

        case Ev::ConnectFailed:
            connected_ = false;
            markOffline(e.now_us);
            retryOrFail(a);
            break;

        case Ev::GotIp:
            a.got_ip = true;
            a.reconnected = phase_ == Phase::Runtime && was_online_;
            a.offline_us = offline_since_us_ ? e.now_us - offline_since_us_ : 0;
            a.attempts_used = backoff_attempt_;
            a.cancel_timer = true;
            ++gen_;                 // any timer already in flight is stale
            timer_pending_ = false;
            connected_ = true;
            was_online_ = true;
            offline_since_us_ = 0;
            backoff_attempt_ = 0;
            boot_retries_ = 0;
            phase_ = Phase::Runtime;
            break;

        case Ev::LostIp:
            connected_ = false;
            markOffline(e.now_us);
            if (e.associated) {
                // Associated without an address: drop the association so the
                // disconnect path runs a fresh connect + DHCP.
                a.disconnect = true;
            } else {
                retryOrFail(a);
            }
            break;

        case Ev::ReconnectDue:
            if (phase_ != Phase::Runtime || e.gen != gen_ || !timer_pending_ ||
                connected_) {
                a.ignored = true;
                break;
            }
            timer_pending_ = false;
            ++reconnect_attempts_;
            a.connect = true;
            break;

        case Ev::WatchdogTick:
            a.restart = phase_ == Phase::Runtime && !connected_ &&
                        backoff::shouldRestart(true, offline_since_us_, e.now_us);
            break;

        case Ev::BootGiveUp:
            // GOT_IP won the race, or these credentials have worked
            // before: stay on STA and let the reconnect logic carry on.
            if (connected_ || phase_ == Phase::Runtime) break;
            ++gen_;
            timer_pending_ = false;
            a.cancel_timer = true;
            a.portal = true;
            phase_ = Phase::Portal;
            break;
        }
        return a;
    }

    Phase    phase() const              { return phase_; }
    bool     connected() const          { return connected_; }
    int64_t  offlineSinceUs() const     { return offline_since_us_; }
    uint32_t disconnects() const        { return disconnects_; }
    uint32_t reconnectAttempts() const  { return reconnect_attempts_; }
    int32_t  lastReason() const         { return last_reason_; }
    uint32_t backoffAttempt() const     { return backoff_attempt_; }

private:
    void markOffline(int64_t now_us) {
        if (offline_since_us_ == 0) offline_since_us_ = now_us > 0 ? now_us : 1;
    }

    void retryOrFail(Actions& a) {
        if (phase_ == Phase::Runtime) {
            if (timer_pending_) return;  // one reconnect in flight at a time
            ++gen_;
            timer_pending_ = true;
            a.schedule = true;
            a.gen = gen_;
            a.attempt = backoff_attempt_ + 1;
            a.delay_ms = backoff::delayMs(backoff_attempt_++);
        } else if (boot_retries_ < kBootRetries) {
            ++boot_retries_;
            a.connect = true;
            a.attempt = boot_retries_;
        } else {
            a.fail = true;
        }
    }

    Phase    phase_;
    bool     connected_          = false;
    bool     was_online_         = false;  // had an IP during this boot
    bool     timer_pending_      = false;
    uint32_t gen_                = 0;
    int64_t  offline_since_us_   = 0;
    uint32_t backoff_attempt_    = 0;
    uint32_t boot_retries_       = 0;
    uint32_t reconnect_attempts_ = 0;
    uint32_t disconnects_        = 0;
    int32_t  last_reason_        = 0;
};

}  // namespace sup
}  // namespace wifi
