/*
 * Wi-Fi reconnect policy — pure logic, no ESP-IDF dependencies, so the
 * native tests can check it (tests/test_wifi_backoff.cpp).
 */
#pragma once

#include <stdint.h>

namespace wifi {
namespace backoff {

/// First reconnect delay; doubles per attempt up to kMaxDelayMs.
constexpr uint32_t kBaseDelayMs = 1000;
constexpr uint32_t kMaxDelayMs  = 30000;

/// Restart the chip after this long without an IP (only once we have
/// had one: a never-connected boot is handled by the captive portal).
constexpr int64_t kNoIpRestartUs = 5LL * 60 * 1000 * 1000;

/// Delay before reconnect attempt `attempt` (0-based): 1, 2, 4, 8, 16,
/// 30, 30, ... seconds.
constexpr uint32_t delayMs(uint32_t attempt) {
    uint32_t d = kBaseDelayMs;
    for (uint32_t i = 0; i < attempt && d < kMaxDelayMs; ++i) d *= 2;
    return d < kMaxDelayMs ? d : kMaxDelayMs;
}

/// True when the no-IP watchdog should restart the chip.
///   offline_since_us: time the IP was lost, 0 while we have one.
///   armed:            we have had an IP (or this boot follows a
///                     watchdog restart).
constexpr bool shouldRestart(bool armed, int64_t offline_since_us,
                             int64_t now_us) {
    return armed && offline_since_us > 0 &&
           now_us - offline_since_us >= kNoIpRestartUs;
}

}  // namespace backoff
}  // namespace wifi
