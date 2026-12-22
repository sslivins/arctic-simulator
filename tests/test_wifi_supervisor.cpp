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
    CHECK(bootPhase(false, false, 0) == Phase::Portal);
    CHECK(bootPhase(false, true, 0) == Phase::Portal);
    CHECK(bootPhase(true, false, 0) == Phase::Boot);   // unproven creds
    CHECK(bootPhase(true, true, 0) == Phase::Runtime); // worked before
    CHECK(bootPhase(true, true, kMaxNoIpRestarts - 1) == Phase::Runtime);
    // After ~30 min of no-IP restarts, offer the portal again.
    CHECK(bootPhase(true, true, kMaxNoIpRestarts) == Phase::Boot);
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
    Actions a = s.handle(ev(Ev::Disconnected, 3 * S, 201));
    for (uint32_t i = 0; i < kBootRetries * 3; ++i) {
        CHECK(a.schedule && !a.fail);
        CHECK(s.handle(ev(Ev::ReconnectDue, 4 * S, 0, a.gen)).connect);
        a = s.handle(ev(Ev::Disconnected, 5 * S, 201));
    }
    const Actions give = s.handle(ev(Ev::BootGiveUp, 5 * S));
    CHECK(!give.fail && !give.portal && s.phase() == Phase::Runtime);
    CHECK(s.handle(ev(Ev::WatchdogTick, 2 * S + kNoIpRestartUs)).restart);
    // First connect after such a boot is "Connected", not "Reconnected".
    Supervisor t(Phase::Runtime, S);
    const Actions ip = t.handle(ev(Ev::GotIp, 3 * S));
    CHECK(ip.got_ip && !ip.reconnected);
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
    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("wifi_supervisor: all tests passed\n");
    return 0;
}
