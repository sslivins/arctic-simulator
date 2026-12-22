// ---------------------------------------------------------------------------
// Unit tests for the Wi-Fi reconnect policy (main/wifi_backoff.h).
//
// The bench simulator once gave up after 5 back-to-back reconnects and stayed
// offline for days; these pin the backoff sequence and the no-IP watchdog.
// ---------------------------------------------------------------------------

#include "wifi_backoff.h"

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

using namespace wifi::backoff;

void test_delay_doubles_then_caps() {
    CHECK(delayMs(0) == 1000);
    CHECK(delayMs(1) == 2000);
    CHECK(delayMs(2) == 4000);
    CHECK(delayMs(3) == 8000);
    CHECK(delayMs(4) == 16000);
    CHECK(delayMs(5) == 30000);
    CHECK(delayMs(6) == 30000);
}

void test_delay_never_gives_up_or_overflows() {
    // Every attempt gets a finite, capped, non-zero delay: there is no
    // attempt count at which reconnecting stops.
    for (uint32_t a = 0; a < 100000; ++a) {
        const uint32_t d = delayMs(a);
        CHECK(d >= kBaseDelayMs && d <= kMaxDelayMs);
    }
    CHECK(delayMs(0xFFFFFFFFu) == kMaxDelayMs);
}

void test_watchdog() {
    const int64_t t0 = 1000000;  // went offline 1 s after boot
    // Never armed (never had an IP): the portal owns that case.
    CHECK(!shouldRestart(false, t0, t0 + kNoIpRestartUs * 10));
    // Online (offline_since == 0): never.
    CHECK(!shouldRestart(true, 0, t0 + kNoIpRestartUs * 10));
    // Offline but not long enough.
    CHECK(!shouldRestart(true, t0, t0 + kNoIpRestartUs - 1));
    // Offline for the full window.
    CHECK(shouldRestart(true, t0, t0 + kNoIpRestartUs));
    CHECK(kNoIpRestartUs == 300LL * 1000 * 1000);
}

}  // namespace

int main() {
    test_delay_doubles_then_caps();
    test_delay_never_gives_up_or_overflows();
    test_watchdog();
    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("wifi_backoff: all tests passed\n");
    return 0;
}
