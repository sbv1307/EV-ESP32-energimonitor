//#define DEBUG
//#define HEADLESS_DEBUG
#include <Preferences.h>
#include <esp_system.h>
#include <time.h>

#include "config.h"
#include "privateConfig.h"
#include "globals.h"
#include "build_timestamp.h"
#include "oled_energy_display.h"

// Global variables to track stack high water marks and initial free heap size
volatile UBaseType_t gNetworkTaskStackHighWater = 0;
volatile UBaseType_t gWifiConnTaskStackHighWater = 0;
volatile UBaseType_t gPulseInputTaskStackHighWater = 0;
volatile UBaseType_t gTeslaTaskStackHighWater = 0;
volatile UBaseType_t gConfigurationTaskStackHighWater = 0;
volatile UBaseType_t gButtonPublishTaskStackHighWater = 0;
volatile UBaseType_t gLedStatusTaskStackHighWater = 0;
volatile UBaseType_t gLedChargeTaskStackHighWater = 0;
volatile UBaseType_t gDirectResetTaskStackHighWater = 0;
volatile UBaseType_t gOledUpdateTaskStackHighWater = 0;
volatile size_t gInitialFreeHeapSize = 0;

// Initialize global variables for display update and smart charging status
bool gDisplayUpdateAvailable = true;
bool gSmartChargingActivated = false;
float gChargeEnergyKwh = 0.0f;
char gChargingStartTime[6] = {0};
float gCurrentEnergyPrice = 0.0f;
float gEnergyPriceRef = 0.0f;
float gEnergyLowPriceLimit = 0.0f;
bool gMqttConnected = false;
volatile bool gControlledPowerCycle = false;
volatile uint8_t gBootResetCause = BOOT_CAUSE_NONE;
static SemaphoreHandle_t hardResetReportMutex = nullptr;
static HardResetReport hardResetReport{};
static bool hardResetReportAvailable = false;

static bool saveHardResetReport(const HardResetReport& report) {
  Preferences pref;
  if (!pref.begin(COUNT_NVS_NAMESPACE, false)) {
    return false;
  }
  const bool saved = pref.putBytes("hard_report", &report, sizeof(report)) == sizeof(report);
  pref.end();
  return saved;
}

static void initializeHardResetReport() {
  hardResetReportMutex = xSemaphoreCreateMutex();
  if (hardResetReportMutex == nullptr) {
    Serial.println("Hard-reset report: mutex allocation failed");
    return;
  }
  Preferences pref;
  if (!pref.begin(COUNT_NVS_NAMESPACE, true)) {
    Serial.println("Hard-reset report: NVS open failed");
    return;
  }
  const size_t size = pref.getBytesLength("hard_report");
  if (size != 0 && (size != sizeof(hardResetReport) ||
                    pref.getBytes("hard_report", &hardResetReport, sizeof(hardResetReport)) != sizeof(hardResetReport))) {
    Serial.println("Hard-reset report: invalid NVS data");
    pref.end();
    return;
  }
  pref.end();
  hardResetReportAvailable = true;
  if (gBootResetCause == BOOT_CAUSE_HARD &&
      (hardResetReport.count == 0 || hardResetReport.outcome != HARD_RESET_REPORT_PENDING)) {
    if (hardResetReport.count < UINT32_MAX) {
      ++hardResetReport.count;
    }
    hardResetReport.lastRequestEpoch = 0;
    hardResetReport.wifiRecovery = 0;
    hardResetReport.outcome = HARD_RESET_REPORT_PENDING;
  }
  if (hardResetReport.count > 0 && hardResetReport.outcome == HARD_RESET_REPORT_PENDING) {
    const esp_reset_reason_t resetReason = esp_reset_reason();
    hardResetReport.outcome = gBootResetCause != BOOT_CAUSE_HARD ? HARD_RESET_REPORT_OTHER :
        resetReason == ESP_RST_POWERON ? HARD_RESET_REPORT_POWER_ON :
        resetReason == ESP_RST_SW ? HARD_RESET_REPORT_SOFTWARE : HARD_RESET_REPORT_OTHER;
    if (!saveHardResetReport(hardResetReport)) {
      Serial.println("Hard-reset report: failed to save boot outcome");
    }
  }
}

bool recordHardResetReport(bool wifiRecovery) {
  if (!hardResetReportAvailable || hardResetReportMutex == nullptr) {
    return false;
  }
  if (xSemaphoreTake(hardResetReportMutex, pdMS_TO_TICKS(500)) != pdTRUE) {
    return false;
  }
  HardResetReport report = hardResetReport;
  if (report.count < UINT32_MAX) {
    ++report.count;
  }
  const time_t now = time(nullptr);
  report.lastRequestEpoch = now >= 1609459200 && static_cast<uint64_t>(now) <= UINT32_MAX
      ? static_cast<uint32_t>(now) : 0;
  report.wifiRecovery = wifiRecovery ? 1 : 0;
  report.outcome = HARD_RESET_REPORT_PENDING;
  const bool saved = saveHardResetReport(report);
  if (saved) {
    hardResetReport = report;
  }
  xSemaphoreGive(hardResetReportMutex);
  return saved;
}

bool getHardResetReport(HardResetReport& report) {
  if (!hardResetReportAvailable || hardResetReportMutex == nullptr) {
    return false;
  }
  if (xSemaphoreTake(hardResetReportMutex, pdMS_TO_TICKS(500)) != pdTRUE) {
    Serial.println("Hard-reset report: mutex unavailable");
    return false;
  }
  report = hardResetReport;
  xSemaphoreGive(hardResetReportMutex);
  return report.count > 0;
}

bool acknowledgeHardResetReport(const HardResetReport& report) {
  if (!hardResetReportAvailable || hardResetReportMutex == nullptr) {
    return false;
  }
  if (xSemaphoreTake(hardResetReportMutex, pdMS_TO_TICKS(500)) != pdTRUE) {
    return false;
  }
  bool acknowledged = false;
  if (sameHardResetReport(report, hardResetReport)) {
    const HardResetReport empty{};
    acknowledged = saveHardResetReport(empty);
    if (acknowledged) {
      hardResetReport = empty;
    }
  }
  xSemaphoreGive(hardResetReportMutex);
  return acknowledged;
}

void saveEnergyLowPriceLimitToNvs() {
  Preferences pref;
  pref.begin(CONFIG_NVS_NAMESPACE, false);
  pref.putFloat("lowPriceLim", gEnergyLowPriceLimit);
  pref.end();
}

void initializeGlobals( TaskParams_t* params ) {

  Preferences pref;
  pref.begin( CONFIG_NVS_NAMESPACE, false);
  
  static unsigned long ptCorrection = pref.getULong("ptCorrection", 0);
  static uint16_t pulse_per_kWh = pref.getUShort("pulse_per_kWh", 100);

  if (pref.isKey("lowPriceLim")) {
    gEnergyLowPriceLimit = pref.getFloat("lowPriceLim", INITIAL_LOW_PRICE_LIMIT);
  } else {
    gEnergyLowPriceLimit = INITIAL_LOW_PRICE_LIMIT;
    pref.putFloat("lowPriceLim", gEnergyLowPriceLimit);
  }

  pref.end();

  Preferences countPref;
  countPref.begin(COUNT_NVS_NAMESPACE, false);
  gControlledPowerCycle = countPref.getBool("controlled_pwr", false);
  countPref.putBool("controlled_pwr", false);
  // Read-and-clear the boot cause so it is reported exactly once, by the boot that followed it.
  gBootResetCause = countPref.getUChar("reset_cause", BOOT_CAUSE_NONE);
  if (gBootResetCause != BOOT_CAUSE_NONE) {
    countPref.putUChar("reset_cause", BOOT_CAUSE_NONE);
  }
  countPref.end();
  initializeHardResetReport();

  static String sketchVersion = String(SKETCH_VERSION) + ". Build at: " + BUILD_TIMESTAMP;
  const char* savedSketchVersion = sketchVersion.c_str();
  const char* savedNvsNamespace = CONFIG_NVS_NAMESPACE;
  
  *params = {
    .wifiSSID       = SSID,
    .wifiPassword   = PASS,
    .mqttBrokerIP   = MQTT_BROKER,
    .mqttBrokerPort = MQTT_PORT,
    .mqttUsername   = MQTT_USER,
    .mqttPassword   = MQTT_PASS,
    .sketchVersion  = savedSketchVersion,
    .nvsNamespace   = savedNvsNamespace,
    .ptCorrection   = ptCorrection,
    .pulse_per_kWh  = pulse_per_kWh
  };

                                    #ifdef HEADLESS_DEBUG
                                      OledEnergyDisplay::showMonitorLine("Globals init");
                                      OledEnergyDisplay::showMonitorLine("SSID: " + String(params->wifiSSID));
                                      OledEnergyDisplay::showMonitorLine("WiFi pw: " + String(params->wifiPassword));
                                      OledEnergyDisplay::showMonitorLine("MQT IP:" + String(params->mqttBrokerIP));
                                      OledEnergyDisplay::showMonitorLine("MQT port: " + String(params->mqttBrokerPort));
                                      OledEnergyDisplay::showMonitorLine("MQT user: " + String(params->mqttUsername));
                                      OledEnergyDisplay::showMonitorLine("MQT pw: " + String(params->mqttPassword));
                                      OledEnergyDisplay::showMonitorLine("Ver: " + String(params->sketchVersion));
                                      OledEnergyDisplay::showMonitorLine("NVS: " + String(params->nvsNamespace));
                                      OledEnergyDisplay::showMonitorLine("PT corr: " + String(params->ptCorrection));
                                      OledEnergyDisplay::showMonitorLine("Pulses/kWh: " + String(params->pulse_per_kWh));
                                    #endif

                                    #ifdef DEBUG
                                      Serial.println("globals: Initialized global parameters:");
                                      Serial.println("globals: WiFi SSID: " + String(params->wifiSSID));
                                      Serial.println("globals: WiFi Password: " + String(params->wifiPassword));   
                                      Serial.println("globals: MQTT Broker IP: " + String(params->mqttBrokerIP));
                                      Serial.println("globals: MQTT Broker Port: " + String(params->mqttBrokerPort));
                                      Serial.println("globals: MQTT Username: " + String(params->mqttUsername));
                                      Serial.println("globals: MQTT Password: " + String(params->mqttPassword));
                                      Serial.println("globals: Sketch Version: " + String(params->sketchVersion));
                                      Serial.println("globals: NVS Namespace: " + String(params->nvsNamespace));
                                      Serial.println("globals: Pulse Time Correction: " + String(params->ptCorrection));
                                      Serial.println("globals: Pulses per kWh: " + String(params->pulse_per_kWh));
                                      Serial.println("-----------------------------------------------------");
                                    #endif    
  
}
