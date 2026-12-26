#pragma once

#include <stdint.h>

enum HardResetReportOutcome : uint8_t {
  HARD_RESET_REPORT_PENDING = 0,
  HARD_RESET_REPORT_POWER_ON = 1,
  HARD_RESET_REPORT_SOFTWARE = 2,
  HARD_RESET_REPORT_OTHER = 3
};

struct HardResetReport {
  uint32_t count;
  uint32_t lastRequestEpoch;
  uint8_t wifiRecovery;
  uint8_t outcome;
  uint8_t reserved[2];
};

constexpr bool hardResetReportReady(const HardResetReport& report, bool mqttConnected) {
  return mqttConnected && report.count > 0 && report.outcome != HARD_RESET_REPORT_PENDING;
}

constexpr bool sameHardResetReport(const HardResetReport& left, const HardResetReport& right) {
  return left.count == right.count && left.lastRequestEpoch == right.lastRequestEpoch &&
         left.wifiRecovery == right.wifiRecovery && left.outcome == right.outcome;
}
