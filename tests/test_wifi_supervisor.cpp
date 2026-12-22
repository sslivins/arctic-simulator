// ---------------------------------------------------------------------------
// Unit tests for the Wi-Fi STA supervisor (main/wifi_supervisor.h): every
// connect / reconnect / restart / portal decision, including the races the
// firmware sees when driver events, the reconnect timer and the watchdog
// interleave.
// ---------------------------------------------------------------------------

#include "wifi_supervisor.h"

#include <cstdint>
#include <cstdio>

namespace {

int g_failures = 0;

#define CHECK(expr)                                                        \
    do {                                                                   \
        if (!(expr)) {                                                     \
            std::fprintf(stderr, "FAIL %s:%d: %s\n",                        \
                         __FILE__, __LINE__, #expr);                       \
            ++g_failures;                                                  \
        }                                                                  \
    } while (0)

using namespace wifi::sup;
using wifi::backoff::kNoIpRestartUs;

constexpr int64_t S = 1000000;  // 1 s in us

Event ev(Ev t, int64_t now, int32_t reason = 0, uint32_t gen = 0,
         bool associated = false) {
    Event e;
    e.type = t;
    e.now_us = now;
    e.reason = reason;
    e.gen = gen;
    e.associated = associated;
    return e;
}

// A supervisor that has connected once and then dropped: Runtime, offline
// since `t`, one reconnect scheduled. Returns that scheduling.
Actions connectThenDrop(Supervisor& s, int64_t t) {
    s.handle(ev(Ev::StaStart, 0));
    s.handle(ev(Ev::GotIp, 1 * S));
    return s.handle(ev(Ev::Disconnected, t, 8));
}

void test_boot_phase() {
    CHECK(bootPhase(false, false) == Phase::Portal);
    CHECK(bootPhase(false, true) == Phase::Portal);
    CHECK(bootPhase(true, false) == Phase::Boot);   // unproven creds
    CHECK(bootPhase(true, true) == Phase::Runtime); // worked before: never
                                                    // the portal on an outage
}

void test_cred_hash_binds_the_credential_set() {
    const uint32_t h = credHash("y'all 2.4ghz", "secret");
    CHECK(h != 0);
    CHECK(h == credHash("y'all 2.4ghz", "secret"));
    CHECK(h != credHash("y'all 2.4ghz", "secret2"));  // password changed
    CHECK(h != credHash("other", "secret"));          // SSID changed
    CHECK(credHash("ab", "") != credHash("a", "b"));  // field boundary
    CHECK(credHash("open", "") == credHash("open", nullptr));  // open network
    CHECK(credHash("", "") != 0);
}

void test_boot_gives_up_after_quick_retries() {
    Supervisor s(Phase::Boot, 0);
    CHECK(s.handle(ev(Ev::StaStart, 0)).connect);
    for (uint32_t i = 1; i <= kBootRetries; ++i) {
        const Actions a = s.handle(ev(Ev::Disconnected, i * S, 201));
        CHECK(a.connect && a.attempt == i && !a.fail && !a.schedule);
    }
    const Actions a = s.handle(ev(Ev::Disconnected, 9 * S, 201));
    CHECK(a.fail && !a.connect && !a.schedule);
    // Boot phase never restarts the chip: the portal owns that case.
    CHECK(!s.handle(ev(Ev::WatchdogTick, 9 * S + kNoIpRestartUs)).restart);
}

void test_runtime_backoff_never_gives_up() {
    Supervisor s(Phase::Boot, 0);
    const Actions first = connectThenDrop(s, 10 * S);
    CHECK(s.phase() == Phase::Runtime);
    CHECK(first.schedule && first.delay_ms == 1000 && first.attempt == 1);
    uint32_t gen = first.gen;
    const uint32_t want[] = {2000, 4000, 8000, 16000, 30000, 30000, 30000};
    int64_t t = 11 * S;
    for (uint32_t w : want) {
        const Actions due = s.handle(ev(Ev::ReconnectDue, t, 0, gen));
        CHECK(due.connect && !due.ignored);
        const Actions next = s.handle(ev(Ev::Disconnected, t + S, 202));
        CHECK(next.schedule && next.delay_ms == w && !next.fail);
        gen = next.gen;
        t += 40 * S;
    }
    CHECK(s.reconnectAttempts() == 7);
    CHECK(s.disconnects() == 8);
    CHECK(s.lastReason() == 202);
}

void test_one_reconnect_in_flight() {
    Supervisor s(Phase::Boot, 0);
    const Actions a = connectThenDrop(s, 10 * S);
    CHECK(a.schedule);
    // LOST_IP (not associated) and a second disconnect while the timer is
    // armed must not arm another one.
    CHECK(!s.handle(ev(Ev::LostIp, 10 * S, 0, 0, false)).schedule);
    CHECK(!s.handle(ev(Ev::Disconnected, 11 * S, 202)).schedule);
}

void test_got_ip_makes_inflight_timer_stale() {
    Supervisor s(Phase::Boot, 0);
    const Actions a = connectThenDrop(s, 10 * S);
    // The driver reconnects on its own before our timer fires.
    const Actions ip = s.handle(ev(Ev::GotIp, 10 * S + 500000));
    CHECK(ip.got_ip && ip.cancel_timer && ip.reconnected);
    // The timer callback was already running and posts ReconnectDue anyway.
    const Actions due = s.handle(ev(Ev::ReconnectDue, 11 * S, 0, a.gen));
    CHECK(due.ignored && !due.connect);
    CHECK(s.connected() && s.offlineSinceUs() == 0);
    // Backoff starts again from 1 s on the next drop.
    const Actions again = s.handle(ev(Ev::Disconnected, 20 * S, 8));
    CHECK(again.schedule && again.delay_ms == 1000 && again.gen != a.gen);
    // ...and the old generation is still stale.
    CHECK(s.handle(ev(Ev::ReconnectDue, 21 * S, 0, a.gen)).ignored);
    CHECK(s.handle(ev(Ev::ReconnectDue, 21 * S, 0, again.gen)).connect);
}

void test_got_ip_beats_watchdog() {
    Supervisor s(Phase::Boot, 0);
    connectThenDrop(s, 10 * S);
    const int64_t expiry = 10 * S + kNoIpRestartUs;
    // The IP arrives just as the window closes; the tick queued behind it
    // must see the new state, not the old offline time.
    s.handle(ev(Ev::GotIp, expiry - 1));
    CHECK(!s.handle(ev(Ev::WatchdogTick, expiry + S)).restart);
}

void test_watchdog_restarts_after_window() {
    Supervisor s(Phase::Boot, 0);
    connectThenDrop(s, 10 * S);
    CHECK(!s.handle(ev(Ev::WatchdogTick, 10 * S + kNoIpRestartUs - 1)).restart);
    CHECK(s.handle(ev(Ev::WatchdogTick, 10 * S + kNoIpRestartUs)).restart);
}

void test_lost_ip() {
    Supervisor s(Phase::Boot, 0);
    s.handle(ev(Ev::StaStart, 0));
    s.handle(ev(Ev::GotIp, S));
    // Still associated: drop the association, the disconnect path follows.
    const Actions a = s.handle(ev(Ev::LostIp, 5 * S, 0, 0, true));
    CHECK(a.disconnect && !a.schedule && !s.connected());
    CHECK(s.offlineSinceUs() == 5 * S);
    CHECK(s.handle(ev(Ev::Disconnected, 5 * S, 8)).schedule);
    // Not associated: schedule directly.
    Supervisor u(Phase::Boot, 0);
    u.handle(ev(Ev::GotIp, S));
    const Actions b = u.handle(ev(Ev::LostIp, 5 * S, 0, 0, false));
    CHECK(b.schedule && !b.disconnect);
}

void test_connect_errors_keep_the_chain_going() {
    // esp_wifi_connect() returned an error: no disconnect event will come.
    Supervisor s(Phase::Boot, 0);
    const Actions a = connectThenDrop(s, 10 * S);
    s.handle(ev(Ev::ReconnectDue, 11 * S, 0, a.gen));
    const Actions f = s.handle(ev(Ev::ConnectFailed, 11 * S));
    CHECK(f.schedule && f.delay_ms == 2000);
    // Boot phase: counts as a quick retry, then gives up.
    Supervisor b(Phase::Boot, 0);
    for (uint32_t i = 0; i < kBootRetries; ++i)
        CHECK(b.handle(ev(Ev::ConnectFailed, S)).connect);
    CHECK(b.handle(ev(Ev::ConnectFailed, S)).fail);
}

void test_late_events_after_portal_entry_are_ignored() {
    Supervisor s(Phase::Boot, 0);
    s.handle(ev(Ev::StaStart, 0));
    for (uint32_t i = 0; i <= kBootRetries; ++i)
        s.handle(ev(Ev::Disconnected, S, 201));
    const Actions give = s.handle(ev(Ev::BootGiveUp, 20 * S));
    CHECK(give.portal && give.cancel_timer && s.phase() == Phase::Portal);
    // The STA side of APSTA starts, a late association completes, an IP
    // even arrives: none of it may connect, arm recovery or restart.
    const Actions st = s.handle(ev(Ev::StaStart, 21 * S));
    CHECK(st.ignored && !st.connect);
    const Actions ip = s.handle(ev(Ev::GotIp, 22 * S));
    CHECK(ip.ignored && !ip.got_ip);
    CHECK(s.phase() == Phase::Portal && !s.connected());
    CHECK(s.handle(ev(Ev::Disconnected, 23 * S, 8)).ignored);
    CHECK(s.handle(ev(Ev::LostIp, 23 * S, 0, 0, true)).ignored);
    CHECK(!s.handle(ev(Ev::WatchdogTick, 23 * S + 10 * kNoIpRestartUs)).restart);
}

void test_got_ip_before_give_up_stays_on_sta() {
    // The boot wait timed out, but GOT_IP was processed before BootGiveUp.
    Supervisor s(Phase::Boot, 0);
    s.handle(ev(Ev::StaStart, 0));
    s.handle(ev(Ev::GotIp, 19 * S));
    const Actions give = s.handle(ev(Ev::BootGiveUp, 20 * S));
    CHECK(!give.portal && s.phase() == Phase::Runtime && s.connected());
}

void test_verified_boot_keeps_retrying_with_ap_down() {
    // Credentials that worked before (or a watchdog restart): the AP is
    // down at boot. Never fail to the portal; back off; restart after 5 min.
    Supervisor s(Phase::Runtime, 2 * S);
    CHECK(s.offlineSinceUs() == 2 * S);
    CHECK(s.handle(ev(Ev::StaStart, 2 * S)).connect);
    int64_t t = 3 * S;
    Actions a = s.handle(ev(Ev::Disconnected, t, 201));
    for (uint32_t i = 0; i < kBootRetries * 3; ++i) {
        CHECK(a.schedule && !a.fail);
        t += (int64_t)a.delay_ms * 1000;
        CHECK(s.handle(ev(Ev::ReconnectDue, t, 0, a.gen)).connect);
        a = s.handle(ev(Ev::Disconnected, t, 201));
    }
    const Actions give = s.handle(ev(Ev::BootGiveUp, t));
    CHECK(!give.fail && !give.portal && s.phase() == Phase::Runtime);
    CHECK(s.handle(ev(Ev::WatchdogTick, 2 * S + kNoIpRestartUs)).restart);
    // First connect after such a boot is "Connected", not "Reconnected".
    Supervisor fresh(Phase::Runtime, S);
    const Actions ip = fresh.handle(ev(Ev::GotIp, 3 * S));
    CHECK(ip.got_ip && !ip.reconnected);
}

void test_late_lost_ip_during_connect_does_not_double_connect() {
    // ReconnectDue -> connect in flight -> a late LOST_IP (the driver's IP
    // lost timer) -> must not arm a second timer whose expiry would issue a
    // second esp_wifi_connect() while the first is still running.
    Supervisor s(Phase::Boot, 0);
    const Actions a = connectThenDrop(s, 10 * S);
    CHECK(s.handle(ev(Ev::ReconnectDue, 11 * S, 0, a.gen)).connect);
    CHECK(s.connecting());
    const Actions lost = s.handle(ev(Ev::LostIp, 12 * S, 0, 0, false));
    CHECK(!lost.schedule && !lost.connect && !s.timerPending());
    // A duplicate expiry of the old arming is stale.
    CHECK(s.handle(ev(Ev::ReconnectDue, 13 * S, 0, a.gen)).ignored);
    // STA_START (e.g. a driver restart) doesn't stack a connect either.
    CHECK(s.handle(ev(Ev::StaStart, 13 * S)).ignored);
    // The attempt ends; only now is the next one scheduled.
    const Actions d = s.handle(ev(Ev::Disconnected, 14 * S, 201));
    CHECK(d.schedule && !d.connect && !s.connecting());
    CHECK(s.handle(ev(Ev::ReconnectDue, 14 * S + d.delay_ms * 1000LL, 0,
                      d.gen)).connect);
}

void test_early_expiry_of_a_rearmed_timer_is_ignored() {
    // A callback racing a re-arm reads the new generation and fires early.
    Supervisor s(Phase::Boot, 0);
    const Actions first = connectThenDrop(s, 10 * S);
    CHECK(s.handle(ev(Ev::ReconnectDue, 11 * S, 0, first.gen)).connect);
    const Actions d = s.handle(ev(Ev::Disconnected, 12 * S, 201));
    CHECK(d.schedule && d.delay_ms == 2000);
    CHECK(s.handle(ev(Ev::ReconnectDue, 12 * S + 1, 0, d.gen)).ignored);
    CHECK(s.timerPending());  // the real expiry still counts
    CHECK(s.handle(ev(Ev::ReconnectDue, 14 * S, 0, d.gen)).connect);
}

// What wifi_manager's process() loop does when every esp_wifi_connect()
// fails synchronously: feed ConnectFailed back until no connect is asked
// for. It must terminate without the timer (Runtime) or after the boot
// retries (Boot) — never spin.
int syncFailureLoop(Supervisor& s, Actions a, int64_t now) {
    int connects = 0;
    while (a.connect) {
        ++connects;
        if (connects > 100) break;
        a = s.handle(ev(Ev::ConnectFailed, now));
    }
    return connects;
}

void test_sync_connect_failures_are_bounded() {
    Supervisor r(Phase::Runtime, S);
    const Actions st = r.handle(ev(Ev::StaStart, S));
    CHECK(syncFailureLoop(r, st, S) == 1);  // then waits for the timer
    CHECK(r.timerPending() && !r.connecting());
    Supervisor b(Phase::Boot, 0);
    const Actions bs = b.handle(ev(Ev::StaStart, 0));
    CHECK(syncFailureLoop(b, bs, 0) == (int)kBootRetries + 1);
    CHECK(!b.connecting());
    // Disconnect failure (LOST_IP while associated) goes the same way.
    Supervisor d(Phase::Boot, 0);
    d.handle(ev(Ev::StaStart, 0));
    d.handle(ev(Ev::GotIp, S));
    CHECK(d.handle(ev(Ev::LostIp, 2 * S, 0, 0, true)).disconnect);
    CHECK(d.handle(ev(Ev::ConnectFailed, 2 * S)).schedule);
}

void test_verified_watchdog_restarts_have_no_portal_cap() {
    // Every boot with verified credentials is Runtime, however many no-IP
    // restarts came before: the portal never opens on an outage.
    for (uint32_t boot = 0; boot < 20; ++boot) {
        Supervisor s(bootPhase(true, true), 0, boot);
        CHECK(s.phase() == Phase::Runtime);
        CHECK(!s.handle(ev(Ev::BootGiveUp, 20 * S)).portal);
        const Actions w = s.handle(ev(Ev::WatchdogTick, kNoIpRestartUs + 1));
        CHECK(!w.portal);
        CHECK(w.restart == (boot < kMaxNoIpRestarts));
    }
}

void test_restart_cap_keeps_retrying_in_process() {
    // kMaxNoIpRestarts restarts in a row already: no more restarts, report
    // the cap once, and the reconnect chain carries on forever.
    Supervisor s(Phase::Runtime, 0, kMaxNoIpRestarts);
    CHECK(s.handle(ev(Ev::StaStart, 0)).connect);
    int64_t t = S;
    Actions a = s.handle(ev(Ev::Disconnected, t, 201));
    bool capped_reported = false;
    for (int i = 0; i < 200; ++i) {  // ~100 min of 30 s retries
        CHECK(a.schedule);
        t += (int64_t)a.delay_ms * 1000;
        const Actions w = s.handle(ev(Ev::WatchdogTick, t));
        CHECK(!w.restart && !w.portal);
        if (w.restart_capped) {
            CHECK(!capped_reported);
            capped_reported = true;
        }
        CHECK(s.handle(ev(Ev::ReconnectDue, t, 0, a.gen)).connect);
        a = s.handle(ev(Ev::Disconnected, t, 201));
    }
    CHECK(capped_reported);
    // An IP ends the chain: a later outage may restart again.
    s.handle(ev(Ev::ReconnectDue, t + 30 * S, 0, a.gen));
    CHECK(s.handle(ev(Ev::GotIp, t + 31 * S)).got_ip);
    CHECK(s.priorRestarts() == 0);
    const int64_t drop = t + 40 * S;
    s.handle(ev(Ev::Disconnected, drop, 8));
    CHECK(s.handle(ev(Ev::WatchdogTick, drop + kNoIpRestartUs)).restart);
}

void test_restart_below_cap() {
    Supervisor s(Phase::Runtime, 0, kMaxNoIpRestarts - 1);
    CHECK(s.handle(ev(Ev::WatchdogTick, kNoIpRestartUs + 1)).restart);
}

void test_stalled_connect_at_cap_is_ended() {
    // Capped boot; every connect associates but gets neither GOT_IP nor
    // DISCONNECTED. Each one is ended at kConnectTimeoutUs and the backoff
    // carries on; never a second connect while one is in flight.
    Supervisor s(Phase::Runtime, 0, kMaxNoIpRestarts);
    int64_t t = S;
    Actions a = s.handle(ev(Ev::StaStart, t));
    CHECK(a.connect);
    for (int i = 0; i < 30; ++i) {
        const int64_t started = t;
        const Actions early =
            s.handle(ev(Ev::WatchdogTick, started + kConnectTimeoutUs - 1));
        CHECK(!early.connect && !early.disconnect && !early.restart);
        CHECK(s.connecting());
        t = started + kConnectTimeoutUs;
        const Actions end = s.handle(ev(Ev::WatchdogTick, t));
        CHECK(end.stalled && end.disconnect && end.schedule && !end.connect);
        CHECK(!end.restart && !s.connecting() && s.timerPending());
        // The DISCONNECTED the disconnect produces adds nothing.
        const Actions late = s.handle(ev(Ev::Disconnected, t + 1, 8));
        CHECK(!late.schedule && !late.connect);
        t += (int64_t)end.delay_ms * 1000;
        a = s.handle(ev(Ev::ReconnectDue, t, 0, end.gen));
        CHECK(a.connect);
    }
    CHECK(s.phase() == Phase::Runtime);
}

void test_missed_expiry_at_cap_is_serviced() {
    // Capped boot; the reconnect expiry never arrives (arming failed or the
    // event was dropped). The watchdog tick starts the retry once overdue.
    Supervisor s(Phase::Runtime, 0, kMaxNoIpRestarts);
    CHECK(s.handle(ev(Ev::StaStart, S)).connect);
    int64_t t = 2 * S;
    Actions d = s.handle(ev(Ev::Disconnected, t, 201));
    for (int i = 0; i < 30; ++i) {
        CHECK(d.schedule);
        const int64_t due = t + (int64_t)d.delay_ms * 1000;
        CHECK(!s.handle(ev(Ev::WatchdogTick, due + kRetryOverdueUs - 1)).connect);
        t = due + kRetryOverdueUs;
        const Actions w = s.handle(ev(Ev::WatchdogTick, t));
        CHECK(w.overdue && w.connect && w.cancel_timer && !w.restart);
        CHECK(s.connecting() && !s.timerPending());
        // The missing expiry turning up late is stale.
        CHECK(s.handle(ev(Ev::ReconnectDue, t + 1, 0, d.gen)).ignored);
        d = s.handle(ev(Ev::Disconnected, t + 2, 201));
        t += 2;
    }
    // Stall and overdue handling are Runtime-only (Boot has its own wait).
    Supervisor b(Phase::Boot, 0);
    b.handle(ev(Ev::StaStart, 0));
    CHECK(!b.handle(ev(Ev::WatchdogTick, kConnectTimeoutUs + S)).disconnect);
}

void test_reconnect_due_ignored_when_not_pending() {
    Supervisor s(Phase::Runtime, S);
    // No timer was ever armed for gen 0.
    CHECK(s.handle(ev(Ev::ReconnectDue, 2 * S, 0, 0)).ignored);
}

}  // namespace

int main() {
    test_boot_phase();
    test_boot_gives_up_after_quick_retries();
    test_runtime_backoff_never_gives_up();
    test_one_reconnect_in_flight();
    test_got_ip_makes_inflight_timer_stale();
    test_got_ip_beats_watchdog();
    test_watchdog_restarts_after_window();
    test_lost_ip();
    test_connect_errors_keep_the_chain_going();
    test_late_events_after_portal_entry_are_ignored();
    test_got_ip_before_give_up_stays_on_sta();
    test_verified_boot_keeps_retrying_with_ap_down();
    test_reconnect_due_ignored_when_not_pending();
    test_cred_hash_binds_the_credential_set();
    test_late_lost_ip_during_connect_does_not_double_connect();
    test_early_expiry_of_a_rearmed_timer_is_ignored();
    test_sync_connect_failures_are_bounded();
    test_verified_watchdog_restarts_have_no_portal_cap();
    test_restart_cap_keeps_retrying_in_process();
    test_restart_below_cap();
    test_stalled_connect_at_cap_is_ended();
    test_missed_expiry_at_cap_is_serviced();
    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("wifi_supervisor: all tests passed\n");
    return 0;
}
