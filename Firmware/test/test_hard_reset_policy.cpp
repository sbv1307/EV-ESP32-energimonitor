#include "../lib/config/HardResetPolicy.h"

constexpr ChargingResetGuard lowSamples(ChargingResetGuard guard, uint32_t now, uint32_t end) {
  return now > end ? guard : lowSamples(guard.observe(true, now, 3000), now + 1000, end);
}

constexpr ChargingResetGuard unmeasured;
constexpr ChargingResetGuard almostIdle = lowSamples(unmeasured, 0, 59000);
constexpr ChargingResetGuard idle = almostIdle.observe(true, 60000, 3000);
constexpr ChargingResetGuard stale = idle.observe(true, 63001, 3000);
constexpr ChargingResetGuard charging = idle.observe(false, 61000, 3000);
constexpr ChargingResetGuard stopped = lowSamples(charging, 62000, 122000);
constexpr ChargingResetGuard wrapped(true, true, 0xffff0000U, 0xfffffff0U);
constexpr ChargingResetGuard afterWrap = wrapped.observe(true, 16, 3000);

static_assert(!wifiHardResetNeeded(9, 10, false), "nine failures must not trigger recovery");
static_assert(wifiHardResetNeeded(10, 10, false), "ten failures must trigger recovery");
static_assert(!wifiHardResetNeeded(10, 10, true), "reconnection must cancel recovery");
static_assert(!hardResetBootDelayElapsed(5399999, 5400000), "boot delay must not expire early");
static_assert(hardResetBootDelayElapsed(5400000, 5400000), "boot delay must expire at 90 minutes");
static_assert(!unmeasured.safe(0, 3000, 60000), "missing sensor readings must block reset");
static_assert(!almostIdle.safe(59000, 3000, 60000), "less than 60 seconds must block reset");
static_assert(idle.safe(60000, 3000, 60000), "60 seconds of low readings permits reset");
static_assert(!idle.safe(63001, 3000, 60000), "stale readings must block reset");
static_assert(!stale.safe(63001, 3000, 60000), "sampling gaps restart the idle timer");
static_assert(!charging.safe(61000, 3000, 60000), "charging must block reset");
static_assert(stopped.safe(122000, 3000, 60000), "charging stop must restart the idle timer");
static_assert(afterWrap.safe(16, 3000, 60000), "timer wrap must preserve the idle period");
