//#define DEBUG_CHARGING_SESSION
//#define HEADLESS_DEBUG

#include <Arduino.h>
#include <Preferences.h>
#include <time.h>

#include "ChargingSession.h"
#include "TeslaApi.h"
#include "TeslaSheets.h"
#include "MqttClient.h"
#include "PulseInputTask.h"
#include "oled_energy_display.h"
#include "config.h"
#include "HardResetPolicy.h"
#include "LedTask.h"
#include "PushButtonTask.h"


namespace {
enum class ChargingState {
  Idle,
  StartCandidate,
  Charging,
  EndCandidate
};

struct ChargingSnapshot {
  bool active = false;
  uint64_t startEpoch = 0;
  float startEnergyKwh = 0.0f;
  float startBatteryLevelPercent = 0.0f;
  float startOdometerKm = 0.0f;
};

//static const char* CHARGE_NVS_NAMESPACE = "charging";

static ChargingState gState = ChargingState::Idle;
static ChargingSnapshot gSnapshot;
static bool gSessionInitialized = false;
static bool gHasLastEndEnergy = false;
static float gLastEndEnergyKwh = 0.0f;
static uint32_t gCandidateSinceMs = 0;
static uint32_t gLastSampleMs = 0;
static SemaphoreHandle_t gChargingSensorMutex = nullptr;
static portMUX_TYPE gChargingSensorMux = portMUX_INITIALIZER_UNLOCKED;
static ChargingResetGuard gChargingResetGuard;
static bool gPendingTeslaDataUpload = false;
static String gPendingTeslaDataPayload;

static void formatDateTimeFromEpoch(uint64_t epochSeconds,
                                    char* dateBuf,
                                    size_t dateBufLen,
                                    char* timeBuf,
                                    size_t timeBufLen) {
  struct tm timeinfo;
  bool valid = false;

  if (epochSeconds > 0) {
    time_t ts = (time_t)epochSeconds;
    valid = localtime_r(&ts, &timeinfo) != nullptr;
  }

  if (!valid) {
    memset(&timeinfo, 0, sizeof(timeinfo));
  }

  snprintf(dateBuf, dateBufLen, "%04d-%02d-%02d",
           timeinfo.tm_year + 1900,
           timeinfo.tm_mon + 1,
           timeinfo.tm_mday);

  snprintf(timeBuf, timeBufLen, "%02d:%02d",
           timeinfo.tm_hour,
           timeinfo.tm_min);
}

static void saveSessionToNvs() {
  Preferences pref;
  pref.begin(CHARGE_NVS_NAMESPACE, false);
  pref.putBool("active", gSnapshot.active);
  pref.putULong64("start_epoch", gSnapshot.startEpoch);
  pref.putFloat("start_energy", gSnapshot.startEnergyKwh);
  pref.putFloat("start_level", gSnapshot.startBatteryLevelPercent);
  pref.putFloat("start_odo", gSnapshot.startOdometerKm);
  pref.putBool("last_known", gHasLastEndEnergy);
  pref.putFloat("last_end", gLastEndEnergyKwh);
  pref.end();
}

static void loadSessionFromNvs() {
  Preferences pref;
  pref.begin(CHARGE_NVS_NAMESPACE, true);
  gSnapshot.active = pref.getBool("active", false);
  gSnapshot.startEpoch = pref.getULong64("start_epoch", 0);
  gSnapshot.startEnergyKwh = pref.getFloat("start_energy", 0.0f);
  gSnapshot.startBatteryLevelPercent = pref.getFloat("start_level", 0.0f);
  gSnapshot.startOdometerKm = pref.getFloat("start_odo", 0.0f);
  gHasLastEndEnergy = pref.getBool("last_known", false);
  gLastEndEnergyKwh = pref.getFloat("last_end", 0.0f);
  pref.end();
}

static bool isStartCondition(int analogValue) {
  return analogValue >= (CHARGING_ANALOG_THRESHOLD + CHARGING_ANALOG_HYSTERESIS);
}

static bool isEndCondition(int analogValue) {
  return analogValue <= (CHARGING_ANALOG_THRESHOLD - CHARGING_ANALOG_HYSTERESIS);
}

static bool candidateDurationReached(uint32_t candidateSinceMs, uint32_t requiredSeconds) {
  if (candidateSinceMs == 0) {
    return false;
  }
  return (millis() - candidateSinceMs) >= (requiredSeconds * 1000UL);
}

static bool createStartSnapshot() {
  TeslaTelemetry telemetry;
  String telemetryError;
  if (!teslaGetTelemetry(&telemetry, &telemetryError)) {

                                                                  #ifdef DEBUG_CHARGING_SESSION
                                                                    char logMsg[128] = {0};
                                                                    snprintf(logMsg, sizeof(logMsg), "Charging start telemetry failed: %s", telemetryError.c_str());
                                                                    Serial.println(logMsg);
                                                                  #endif

    publishMqttLogStatus((String("Charging start telemetry failed: ") + telemetryError).c_str(), false);
    return false;
  }

  float latestEnergyKwh = 0.0f;
  if (!getLatestEnergyKwh(&latestEnergyKwh)) {

                                                                  #ifdef DEBUG_CHARGING_SESSION
                                                                    Serial.println("Chargingsession.cpp: Charging start energy snapshot failed");
                                                                  #endif

    publishMqttLogStatus("Charging start energy snapshot failed", false);
    return false;
  }

  const float milesToKm = 1.609344f;
  gSnapshot.active = true;
  time_t now = time(nullptr);
  gSnapshot.startEpoch = now > 0 ? (uint64_t)now : 0;
  gSnapshot.startEnergyKwh = latestEnergyKwh;
  gSnapshot.startBatteryLevelPercent = telemetry.batteryLevelPercent;
  gSnapshot.startOdometerKm = telemetry.odometerMiles * milesToKm;

  saveSessionToNvs();
  requestLastChargeCostReset();

                                                                  #ifdef DEBUG_CHARGING_SESSION
                                                                    Serial.println("Chargingsession.cpp: Charging start snapshot created");
                                                                    Serial.println("Chargingsession.cpp: Start Epoch: ");
                                                                    Serial.println(gSnapshot.startEpoch);
                                                                    Serial.println("Chargingsession.cpp: Start Energy (kWh): ");
                                                                    Serial.println(gSnapshot.startEnergyKwh, 2);
                                                                    Serial.println("Chargingsession.cpp: Start Battery Level (%): ");
                                                                    Serial.println(gSnapshot.startBatteryLevelPercent, 1);  
                                                                    Serial.println("Chargingsession.cpp: Start Odometer (km): ");
                                                                    Serial.println(gSnapshot.startOdometerKm, 1);
                                                                    
                                                                  #endif

  publishMqttLog(MQTT_LOG_SUFFIX, "Charging start captured", false);
  return true;
}

static String buildTeslaDataPayload(const TeslaTelemetry& endTelemetry, float endEnergyKwh) {
  const float milesToKm = 1.609344f;

  const float endRangeKm = endTelemetry.estimatedBatteryRangeMiles * milesToKm;
  const float endOdometerKm = endTelemetry.odometerMiles * milesToKm;

  gChargeEnergyKwh = endEnergyKwh - gSnapshot.startEnergyKwh;

  float lastChargeCost = 0.0f;
  float dailyCost = 0.0f;
  float monthlyCost = 0.0f;
  float quarterlyCost = 0.0f;
  getLatestCostSnapshot(&lastChargeCost, &dailyCost, &monthlyCost, &quarterlyCost);

  float standbyEnergyKwh = 0.0f;
  bool standbyKnown = false;
  if (gHasLastEndEnergy) {
    standbyEnergyKwh = gSnapshot.startEnergyKwh - gLastEndEnergyKwh;
    standbyKnown = true;
  }

  float whPerKm = 0.0f;
  const float distanceKm = endOdometerKm - gSnapshot.startOdometerKm;
  if (distanceKm > 0.001f) {
    whPerKm = (gChargeEnergyKwh * 1000.0f) / distanceKm;
  }

  char endDateBuf[11] = {0};
  char endTimeBuf[6] = {0};
  char startDateBuf[11] = {0};
  char startTimeBuf[6] = {0};

  time_t now = time(nullptr);
  uint64_t endEpoch = now > 0 ? (uint64_t)now : 0;

  formatDateTimeFromEpoch(endEpoch, endDateBuf, sizeof(endDateBuf), endTimeBuf, sizeof(endTimeBuf));
  formatDateTimeFromEpoch(gSnapshot.startEpoch, startDateBuf, sizeof(startDateBuf), startTimeBuf, sizeof(startTimeBuf));

  String standbyField = standbyKnown ? String(standbyEnergyKwh, 2) : String("");

  String payload = String(endDateBuf) + "," +
                   String(endTimeBuf) + "," +
                   String(startTimeBuf) + "," +
                   String(endEnergyKwh, 2) + "," +
                   standbyField + "," +
                   String(gChargeEnergyKwh, 2) + "," +
                   String(lastChargeCost, 2) + "," +
                   String(gSnapshot.startBatteryLevelPercent, 1) + "," +
                   String(endTelemetry.batteryLevelPercent, 1) + "," +
                   String(endRangeKm, 2) + "," +
                   String(endOdometerKm, 0) + "," +
                   String(whPerKm, 1) + "," +
                   String(endTelemetry.latitude, 6) + "," +
                   String(endTelemetry.longitude, 6);

  return payload;
}

static bool finalizeChargingSession(TaskParams_t* params) {
  TeslaTelemetry endTelemetry;
  String telemetryError;
  if (!teslaGetTelemetry(&endTelemetry, &telemetryError)) {
    publishMqttLogStatus((String("Charging end telemetry failed: ") + telemetryError).c_str(), false);
    return false;
  }

  float endEnergyKwh = 0.0f;
  if (!getLatestEnergyKwh(&endEnergyKwh)) {
    publishMqttLogStatus("Charging end energy snapshot failed", false);
    return false;
  }

  String payload = buildTeslaDataPayload(endTelemetry, endEnergyKwh);

  if (!sendTeslaPayloadToGoogleSheets(params, TeslaSheetTarget::TeslaData, payload.c_str())) {
    gPendingTeslaDataPayload = payload;
    gPendingTeslaDataUpload = true;

                                                                #ifdef DEBUG_CHARGING_SESSION
                                                                  Serial.println("Chargingsession.cpp: TeslaData upload pending (WiFi/API)");
                                                                #endif

    publishMqttLog(MQTT_LOG_SUFFIX, "TeslaData upload pending (WiFi/API)", false);
  } else {

                                                                #ifdef DEBUG_CHARGING_SESSION
                                                                  Serial.println("Chargingsession.cpp: TeslaData upload sent");  
                                                                #endif

    publishMqttLog(MQTT_LOG_SUFFIX, "TeslaData upload sent", false);
    publishMqttLogEmail("TeslaData updated", false);
  }

  gLastEndEnergyKwh = endEnergyKwh;
  gHasLastEndEnergy = true;

  gSnapshot.active = false;
  gSnapshot.startEpoch = 0;
  gSnapshot.startEnergyKwh = 0.0f;
  gSnapshot.startBatteryLevelPercent = 0.0f;
  gSnapshot.startOdometerKm = 0.0f;

  resetLowPriceLimitToInitial();

  saveSessionToNvs();
  return true;
}

static void trySendPendingTeslaData(TaskParams_t* params) {
  if (!gPendingTeslaDataUpload || gPendingTeslaDataPayload.isEmpty()) {
    return;
  }

  if (sendTeslaPayloadToGoogleSheets(params, TeslaSheetTarget::TeslaData, gPendingTeslaDataPayload.c_str())) {
    gPendingTeslaDataUpload = false;
    gPendingTeslaDataPayload = "";
    publishMqttLog(MQTT_LOG_SUFFIX, "Pending TeslaData upload sent", false);
    publishMqttLogEmail("TeslaData updated", false);
  }
}
} // namespace

void initChargingSession() {
  if (gSessionInitialized) {
    return;
  }

  loadSessionFromNvs();

  if (CHARGING_ANALOG_GPIO >= 0) {
    gChargingSensorMutex = xSemaphoreCreateMutex();
    if (gChargingSensorMutex == nullptr) {
      OledEnergyDisplay::showMonitorLine("Charge sensor error");
    }
    pinMode(CHARGING_ANALOG_GPIO, INPUT);
    analogReadResolution(12); // 0-4095 range for 12-bit ADC
  }

  if (gSnapshot.active) {
    gState = ChargingState::Charging;
    sendLedCommand(LedId::Charge, "TurnOn");

                                                                #ifdef DEBUG_CHARGING_SESSION
                                                                Serial.println("Chargingsession.cpp: Charging session restored from NVS");
                                                                #endif

    publishMqttLog(MQTT_LOG_SUFFIX, "Charging session restored from NVS", false);
  } else {
    gState = ChargingState::Idle;
    sendLedCommand(LedId::Charge, "TurnOff");

                                                                #ifdef DEBUG_CHARGING_SESSION
                                                                Serial.println("Chargingsession.cpp: No active charging session in NVS; starting in Idle state");
                                                                #endif

  }

  gSessionInitialized = true;
}

// Reads the SCT01-T10/50A AC current sensor connected to `gpio` and returns the
// RMS amplitude of the AC component as a 12-bit ADC count.
// The input waveform is expected to be biased near the ADC mid-point, but the
// function estimates the actual DC offset for each sample window so resistor
// tolerance and ADC offset do not skew the result.
static int readAcRms(int gpio) {
  double mean = 0.0;
  double sumSquares = 0.0;

  for (int i = 0; i < CHARGING_AC_SAMPLE_COUNT; ++i) {
    const double sample = analogRead(gpio);
    const double delta = sample - mean;
    mean += delta / (i + 1);
    const double centered = sample - mean;
    sumSquares += delta * centered;
    delay(1); // 1 ms per sample → CHARGING_AC_SAMPLE_COUNT ms total window
  }

  return CHARGING_AC_SAMPLE_COUNT > 0
           ? (int)lround(sqrt(sumSquares / CHARGING_AC_SAMPLE_COUNT))
           : 0;
}

static bool sampleChargingSensor(int& analogValue) {
  if (CHARGING_ANALOG_GPIO < 0 || gChargingSensorMutex == nullptr ||
      xSemaphoreTake(gChargingSensorMutex, pdMS_TO_TICKS(250)) != pdTRUE) {
    return false;
  }
  analogValue = readAcRms(CHARGING_ANALOG_GPIO);
  const uint32_t now = millis();
  portENTER_CRITICAL(&gChargingSensorMux);
  gChargingResetGuard = gChargingResetGuard.observe(isEndCondition(analogValue), now,
                                                    CHARGING_ANALOG_SAMPLE_INTERVAL_MS * 3);
  portEXIT_CRITICAL(&gChargingSensorMux);
  xSemaphoreGive(gChargingSensorMutex);
  return true;
}

bool isChargingSensorSafeForHardReset() {
  int analogValue = 0;
  if (!sampleChargingSensor(analogValue)) {
    return false;
  }
  const uint32_t now = millis();
  portENTER_CRITICAL(&gChargingSensorMux);
  const bool safe = gChargingResetGuard.safe(now, CHARGING_ANALOG_SAMPLE_INTERVAL_MS * 3,
                                            CHARGING_STOP_RESET_DELAY_MS);
  portEXIT_CRITICAL(&gChargingSensorMux);
  return safe;
}

void handleChargingSession(TaskParams_t* params) {
  if (CHARGING_ANALOG_GPIO < 0) {
    return;
  }

  if (!gSessionInitialized) {
    initChargingSession();
  }

  trySendPendingTeslaData(params);

  uint32_t nowMs = millis();
  if ((nowMs - gLastSampleMs) < CHARGING_ANALOG_SAMPLE_INTERVAL_MS) {
    return;
  }
  gLastSampleMs = nowMs;

  int analogValue = 0;
  if (!sampleChargingSensor(analogValue)) {
    return;
  }

                                                            #ifdef DEBUG_CHARGING_SESSION
                                                            static int lastSerialLoggedAnalogValue = -1;
                                                            if (analogValue != lastSerialLoggedAnalogValue) {
                                                              Serial.print("ChargingSession.cpp: Charging session state: ");
                                                              switch (gState) {
                                                                case ChargingState::Idle:
                                                                  Serial.print("Idle");
                                                                  break;
                                                                case ChargingState::StartCandidate:
                                                                  Serial.print("StartCandidate");
                                                                  break;
                                                                case ChargingState::Charging:
                                                                  Serial.print("Charging");
                                                                  break;
                                                                case ChargingState::EndCandidate:
                                                                  Serial.print("EndCandidate");
                                                                  break;
                                                              }
                                                              Serial.println();
                                                              Serial.print("ChargingSession.cpp: Charging threshold: ");
                                                              Serial.print(CHARGING_ANALOG_THRESHOLD);
                                                              Serial.print(" Analog value: ");
                                                              Serial.println(analogValue);
                                                              lastSerialLoggedAnalogValue = analogValue;
                                                            }
                                                            #endif

  switch (gState) {
    case ChargingState::Idle:
      if (isStartCondition(analogValue)) {
        gState = ChargingState::StartCandidate;
        gCandidateSinceMs = nowMs;
      }
      break;

    case ChargingState::StartCandidate:
      if (!isStartCondition(analogValue)) {
        gState = ChargingState::Idle;
        gCandidateSinceMs = 0;
        break;
      }
      if (candidateDurationReached(gCandidateSinceMs, CHARGING_START_CONFIRM_SECONDS)) {
        if (createStartSnapshot()) {
          gState = ChargingState::Charging;
        } else {
          gState = ChargingState::Idle;
        }
        gCandidateSinceMs = 0;
      }
      break;

    case ChargingState::Charging:
      if (isEndCondition(analogValue)) {
        gState = ChargingState::EndCandidate;
        gCandidateSinceMs = nowMs;
      }
      break;

    case ChargingState::EndCandidate:
      if (!isEndCondition(analogValue)) {
        gState = ChargingState::Charging;
        gCandidateSinceMs = 0;
        break;
      }
      if (candidateDurationReached(gCandidateSinceMs, CHARGING_END_CONFIRM_SECONDS)) {
        if (finalizeChargingSession(params)) {
          gState = ChargingState::Idle;
        } else {
          gState = ChargingState::EndCandidate;
          gCandidateSinceMs = nowMs;

                                                                #ifdef DEBUG_CHARGING_SESSION
                                                                  Serial.println("Chargingsession.cpp: Charging end finalization failed; remaining in EndCandidate");
                                                                #endif

          publishMqttLog(MQTT_LOG_SUFFIX, "Charging end finalization failed; retry pending", false);
          break;
        }
        gCandidateSinceMs = 0;
      }
      break;
  }

                                                                #ifdef  HEADLESS_DEBUG
                                                                static int lastHeadlessLoggedAnalogValue = -1;
                                                                static ChargingState lastHeadlessLoggedState = ChargingState::Idle;
                                                                const int analogLogDelta = max(1, CHARGING_ANALOG_HYSTERESIS / 2);
                                                                const bool stateChanged = gState != lastHeadlessLoggedState;
                                                                const bool analogChangedSignificantly =
                                                                  lastHeadlessLoggedAnalogValue < 0 ||
                                                                  abs(analogValue - lastHeadlessLoggedAnalogValue) >= analogLogDelta;
                                                                if (stateChanged || analogChangedSignificantly) {
                                                                  char stateStr[16] = {0};
                                                                  switch (gState) {
                                                                    case ChargingState::Idle:
                                                                      snprintf(stateStr, sizeof(stateStr), "Idle");
                                                                      break;
                                                                    case ChargingState::StartCandidate:
                                                                      snprintf(stateStr, sizeof(stateStr), "StartCandidate");
                                                                      break;
                                                                    case ChargingState::Charging:
                                                                      snprintf(stateStr, sizeof(stateStr), "Charging");
                                                                      break;
                                                                    case ChargingState::EndCandidate:
                                                                      snprintf(stateStr, sizeof(stateStr), "EndCandidate");
                                                                      break;
                                                                  }
                                                                  char logMsg[128] = {0};
                                                                  snprintf(logMsg, sizeof(logMsg), "Chg state: %s, %d", stateStr, analogValue);
                                                                  OledEnergyDisplay::showMonitorLine(logMsg);
                                                                  lastHeadlessLoggedAnalogValue = analogValue;
                                                                  lastHeadlessLoggedState = gState;
                                                                }

                                                                #endif



  // LED-Charge is a dedicated indicator now, so it reflects charging state
  // independent of MQTT connectivity (unlike the shared status LED it used to be).
  if (gState == ChargingState::Charging) {
    sendLedCommand(LedId::Charge, "TurnOn");
  } else {
    sendLedCommand(LedId::Charge, "TurnOff");
  }

}

bool isChargingSessionCharging() {
  return gState == ChargingState::Charging;
}
