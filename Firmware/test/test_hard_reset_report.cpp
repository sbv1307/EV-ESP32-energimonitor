#include "../lib/config/HardResetReport.h"

constexpr HardResetReport none = {0, 0, 0, HARD_RESET_REPORT_PENDING, {0, 0}};
constexpr HardResetReport pending = {1, 0, 1, HARD_RESET_REPORT_PENDING, {0, 0}};
constexpr HardResetReport completed = {1, 0, 1, HARD_RESET_REPORT_POWER_ON, {0, 0}};
constexpr HardResetReport fallback = {1, 0, 1, HARD_RESET_REPORT_SOFTWARE, {0, 0}};
constexpr HardResetReport later = {2, 0, 0, HARD_RESET_REPORT_PENDING, {0, 0}};

static_assert(!hardResetReportReady(none, true), "no report must not be published");
static_assert(!hardResetReportReady(pending, true), "wait for the boot after the request");
static_assert(!hardResetReportReady(completed, false), "wait for the MQTT connection");
static_assert(hardResetReportReady(completed, true), "publish a completed reset after connection");
static_assert(hardResetReportReady(fallback, true), "also publish software fallback");
static_assert(sameHardResetReport(completed, completed), "an unchanged report can be acknowledged");
static_assert(!sameHardResetReport(completed, later), "do not clear a newer reset report");
