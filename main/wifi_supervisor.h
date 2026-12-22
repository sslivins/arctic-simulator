/*
 * Wi-Fi STA supervisor — the single owner of connect / reconnect / restart
 * decisions. Pure logic, no ESP-IDF dependencies, so the native tests can
 * drive every transition (tests/test_wifi_supervisor.cpp).
 *
 * wifi_manager.cpp feeds it events from one task, in order (driver events,
 * reconnect-timer expiry, watchdog ticks, the boot wait giving up), and
 * carries out the Actions it returns. Because only that task touches the
 * state, a reconnect timer that fires just after GOT_IP, or a watchdog
 * tick queued behind GOT_IP, is judged against the up-to-date state.
 *
 * Invariants:
 *   - at most one esp_wifi_connect() in flight: a connect is "in flight"
 *     from the moment it is issued until DISCONNECTED, GOT_IP, a
 *     synchronous connect error or kConnectTimeoutUs (Runtime: associated
 *     but no DHCP answer, say) ends it; nothing starts another meanwhile;
 *   - at most one reconnect timer armed, and only while no connect is in
 *     flight; its expiry counts only if it carries the current generation
 *     and its due time has passed. If the expiry never arrives (the timer
 *     failed to arm, or the event was dropped), the watchdog tick starts
 *     the retry once it is kRetryOverdueUs late — so Runtime never stalls
 *     with nothing in flight and nothing pending.
 */
#pragma once

#include "wifi_backoff.h"

#include <stdint.h>

namespace wifi {
namespace sup {

/// Boot:    these credentials have never produced an IP — a few quick
///          tries, then the portal.
/// Runtime: they have (this boot, or before: see bootPhase) — keep
///          reconnecting forever with backoff, restart after 5 min without
///          an IP (at most kMaxNoIpRestarts times in a row, then just keep
///          retrying), never open the portal.
/// Portal:  provisioning owns the radio; STA/IP events are ignored.
enum class Phase : uint8_t { Boot, Runtime, Portal };

/// Quick connect attempts in the Boot phase before giving up.
constexpr uint32_t kBootRetries = 5;

/// Consecutive no-IP watchdog restarts (no IP in between) before the
/// watchdog stops restarting; STA retries then carry on in-process forever.
constexpr uint32_t kMaxNoIpRestarts = 6;

/// Runtime: a connect with neither GOT_IP nor DISCONNECTED after this long
/// (associated but DHCP never answered, say) is ended with a disconnect,
/// and the backoff carries on.
constexpr int64_t kConnectTimeoutUs = 40LL * 1000 * 1000;

/// Runtime: a reconnect whose timer expiry hasn't arrived this long after
/// it was due is started by the watchdog tick instead.
constexpr int64_t kRetryOverdueUs = 5LL * 1000 * 1000;

/// Phase to start in.
///   have_creds: an SSID is configured (NVS or Kconfig).
///   verified:   exactly these credentials have produced an IP before
///               (credHash matches the stored one).
constexpr Phase bootPhase(bool have_creds, bool verified) {
    return !have_creds ? Phase::Portal
         : verified    ? Phase::Runtime
                       : Phase::Boot;
}

/// Fingerprint of a credential set (FNV-1a over ssid, NUL, password), stored
/// with the "verified" flag so that changed credentials — saved from the
/// portal or built in through Kconfig — are not treated as verified. Never 0.
inline uint32_t credHash(const char* ssid, const char* pass) {
    uint32_t h = 2166136261u;
    auto mix = [&h](const char* s) {
        for (; s && *s; ++s) { h ^= (uint8_t)*s; h *= 16777619u; }
        h ^= 0; h *= 16777619u;  // terminator: ("ab","") != ("a","b")
    };
    mix(ssid);
    mix(pass);
    return h ? h : 1;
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
    bool     restart_capped = false; // ...but kMaxNoIpRestarts already used
                                     //   (set once; keep retrying instead)
    bool     stalled       = false;  // WatchdogTick ended a stalled connect
    bool     overdue       = false;  // WatchdogTick started an overdue retry
    bool     portal        = false;  // BootGiveUp: entered the portal
    bool     ignored       = false;  // stale or out-of-phase event
};

class Supervisor {
public:
    /// prior_restarts: consecutive no-IP watchdog restarts that led to this
    /// boot (0 after a power-on or any other reset).
    Supervisor(Phase start, int64_t now_us, uint32_t prior_restarts = 0)
        : phase_(start), prior_restarts_(prior_restarts) {
        // Runtime from the first instant (verified creds): we are offline
        // until the first IP, and the no-IP watchdog counts from boot.
        if (start == Phase::Runtime) offline_since_us_ = now_us > 0 ? now_us : 1;
    }

    Actions handle(const Event& e) {
        Actions a;
        last_now_us_ = e.now_us;
        if (phase_ == Phase::Portal && e.type != Ev::BootGiveUp) {
            a.ignored = true;  // provisioning owns the radio now
            return a;
        }
        switch (e.type) {
        case Ev::StaStart:
            if (connecting_) { a.ignored = true; break; }
            startConnect(a);
            break;

        case Ev::Disconnected:
            connecting_ = false;
            connected_ = false;
            ++disconnects_;
            last_reason_ = e.reason;
            markOffline(e.now_us);
            retryOrFail(a);
            break;

        case Ev::ConnectFailed:
            connecting_ = false;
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
            connecting_ = false;
            connected_ = true;
            was_online_ = true;
            offline_since_us_ = 0;
            backoff_attempt_ = 0;
            boot_retries_ = 0;
            prior_restarts_ = 0;      // the chain of no-IP restarts is over
            restart_capped_ = false;
            phase_ = Phase::Runtime;
            break;

        case Ev::LostIp:
            connected_ = false;
            markOffline(e.now_us);
            if (e.associated) {
                // Associated without an address: drop the association so the
                // disconnect path runs a fresh connect + DHCP.
                a.disconnect = true;
            } else if (connecting_) {
                // A late LOST_IP while a connect is in flight: that attempt
                // ends in GOT_IP or DISCONNECTED, which decides what's next.
                a.ignored = true;
            } else {
                retryOrFail(a);
            }
            break;

        case Ev::ReconnectDue:
            if (phase_ != Phase::Runtime || e.gen != gen_ || !timer_pending_ ||
                e.now_us < due_us_ || connected_) {
                a.ignored = true;
                break;
            }
            timer_pending_ = false;
            if (connecting_) {  // not reachable by construction; stay single
                a.ignored = true;
                break;
            }
            ++reconnect_attempts_;
            startConnect(a);
            break;

        case Ev::WatchdogTick: {
            if (phase_ == Phase::Runtime && connecting_ &&
                e.now_us - connect_started_us_ >= kConnectTimeoutUs) {
                // Neither GOT_IP nor DISCONNECTED: end this attempt here.
                // The DISCONNECTED the disconnect may produce finds the
                // retry already pending and adds nothing.
                connecting_ = false;
                markOffline(e.now_us);
                a.stalled = true;
                a.disconnect = true;
                retryOrFail(a);
            } else if (phase_ == Phase::Runtime && timer_pending_ &&
                       !connecting_ && !connected_ &&
                       e.now_us - due_us_ >= kRetryOverdueUs) {
                // The expiry never came (arming failed, event dropped).
                ++gen_;              // a late expiry is now stale
                timer_pending_ = false;
                a.cancel_timer = true;
                a.overdue = true;
                ++reconnect_attempts_;
                startConnect(a);
            }
            const bool due = phase_ == Phase::Runtime && !connected_ &&
                backoff::shouldRestart(true, offline_since_us_, e.now_us);
            if (!due) break;
            if (prior_restarts_ < kMaxNoIpRestarts) {
                a.restart = true;
            } else if (!restart_capped_) {
                restart_capped_ = true;
                a.restart_capped = true;
            }
            break;
        }

        case Ev::BootGiveUp:
            // GOT_IP won the race, or these credentials have worked
            // before: stay on STA and let the reconnect logic carry on.
            if (connected_ || phase_ != Phase::Boot) break;
            ++gen_;
            timer_pending_ = false;
            connecting_ = false;
            a.cancel_timer = true;
            a.portal = true;
            phase_ = Phase::Portal;
            break;
        }
        return a;
    }

    Phase    phase() const              { return phase_; }
    bool     connected() const          { return connected_; }
    bool     connecting() const         { return connecting_; }
    bool     timerPending() const       { return timer_pending_; }
    int64_t  offlineSinceUs() const     { return offline_since_us_; }
    uint32_t disconnects() const        { return disconnects_; }
    uint32_t reconnectAttempts() const  { return reconnect_attempts_; }
    int32_t  lastReason() const         { return last_reason_; }
    uint32_t backoffAttempt() const     { return backoff_attempt_; }
    uint32_t priorRestarts() const      { return prior_restarts_; }

private:
    void markOffline(int64_t now_us) {
        if (offline_since_us_ == 0) offline_since_us_ = now_us > 0 ? now_us : 1;
    }

    void startConnect(Actions& a) {
        connecting_ = true;
        connect_started_us_ = last_now_us_;
        a.connect = true;
    }

    void retryOrFail(Actions& a) {
        if (phase_ == Phase::Runtime) {
            if (timer_pending_ || connecting_) return;  // one at a time
            ++gen_;
            timer_pending_ = true;
            a.schedule = true;
            a.gen = gen_;
            a.attempt = backoff_attempt_ + 1;
            a.delay_ms = backoff::delayMs(backoff_attempt_++);
            due_us_ = last_now_us_ + (int64_t)a.delay_ms * 1000;
        } else if (boot_retries_ < kBootRetries) {
            ++boot_retries_;
            a.attempt = boot_retries_;
            startConnect(a);
        } else {
            a.fail = true;
        }
    }

    Phase    phase_;
    uint32_t prior_restarts_;
    bool     restart_capped_     = false;
    bool     connected_          = false;
    bool     connecting_         = false;  // an esp_wifi_connect() is in flight
    bool     was_online_         = false;  // had an IP during this boot
    bool     timer_pending_      = false;
    uint32_t gen_                = 0;
    int64_t  due_us_             = 0;      // pending timer's due time
    int64_t  connect_started_us_ = 0;      // in-flight connect's start
    int64_t  last_now_us_        = 0;
    int64_t  offline_since_us_   = 0;
    uint32_t backoff_attempt_    = 0;
    uint32_t boot_retries_       = 0;
    uint32_t reconnect_attempts_ = 0;
    uint32_t disconnects_        = 0;
    int32_t  last_reason_        = 0;
};

}  // namespace sup
}  // namespace wifi
