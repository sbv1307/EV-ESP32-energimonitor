#pragma once

#include <stdint.h>

constexpr bool wifiHardResetNeeded(uint32_t failures, uint32_t limit, bool connected) {
  return !connected && failures >= limit;
}

constexpr bool hardResetBootDelayElapsed(uint64_t uptimeMs, uint64_t delayMs) {
  return uptimeMs >= delayMs;
}

struct ChargingResetGuard {
  bool sampled;
  bool low;
  uint32_t lowSinceMs;
  uint32_t lastSampleMs;

  constexpr ChargingResetGuard(bool sampledValue = false, bool lowValue = false,
                               uint32_t lowSince = 0, uint32_t lastSample = 0)
      : sampled(sampledValue), low(lowValue), lowSinceMs(lowSince), lastSampleMs(lastSample) {}

  constexpr ChargingResetGuard observe(bool currentLow, uint32_t now, uint32_t maxGapMs) const {
    return ChargingResetGuard(true, currentLow,
                              currentLow && low && sampled && now - lastSampleMs <= maxGapMs
                                  ? lowSinceMs : now,
                              now);
  }

  constexpr bool safe(uint32_t now, uint32_t maxGapMs, uint32_t requiredLowMs) const {
    return sampled && low && now - lastSampleMs <= maxGapMs &&
           now - lowSinceMs >= requiredLowMs;
  }
};
