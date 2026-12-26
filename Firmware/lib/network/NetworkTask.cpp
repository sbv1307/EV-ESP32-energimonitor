//#define DEBUG
#define STACK_WATERMARK

#include <Arduino.h>
#include <WiFi.h>
#include <time.h>
#include <esp_timer.h>

#include "NetworkTask.h"
#include "globals.h"
#include "OtaService.h"
#include "MqttClient.h"
#include "oled_energy_display.h"
#include "PushButtonTask.h"
#include "config.h"



static TaskHandle_t networkTaskHandle = nullptr;
static TaskHandle_t wifiConnectionTaskHandle = nullptr;
static portMUX_TYPE wifiFailureMux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t consecutiveWifiConnectionFailures = 0;
static constexpr BaseType_t kNetworkTaskCore = 1;
static constexpr UBaseType_t kNetworkTaskPriority = 2;

static bool isWiFiConnectionActive() {
  wl_status_t status = WiFi.status();
  return status == WL_CONNECTED || status == WL_IDLE_STATUS || wifiConnectionTaskHandle != nullptr;
}

static void configureTime() {
  configTzTime("CET-1CEST,M3.5.0/2,M10.5.0/3",
               "pool.ntp.org",
               "time.nist.gov",
               "time.google.com");
}

static void networkTask(void* pvParameters) {
  otaInit();
  mqttInit( (TaskParams_t*)pvParameters );
  OledEnergyDisplay::showMonitorLine("Net task init");

                                                    #ifdef DEBUG
                                                    Serial.println("NetworkTask: Network Task initializing...\n");
                                                    #endif
  
  for (;;) {
    otaHandle();
    mqttLoop((TaskParams_t*)pvParameters);
    processPushButtonCommands();

    vTaskDelay(pdMS_TO_TICKS(isOtaInProgress() ? 1 : 10));

                                                    #ifdef STACK_WATERMARK
                                                    static uint32_t lastLog = 0;
                                                    if (millis() - lastLog > 5000) {
                                                      lastLog = millis();
                                                      gNetworkTaskStackHighWater = uxTaskGetStackHighWaterMark(nullptr);
                                                    }
                                                    #endif
  }
}

/* ###################################################################################################
 *                  W I F I   C O N N E C T I O N   T A S K
 * ###################################################################################################
 *  This task handles the WiFi connection process. It attempts to connect to the specified SSID and
 *  password, and upon successful connection, it starts the main network task.
 */
static void wifiConnectionTask(void* pvParameters) {
  TaskParams_t* params = (TaskParams_t*)pvParameters;
 
                                                    #ifdef DEBUG
                                                    // Debug: Print initialized parameters
                                                    Serial.println("wifiConnectionTask: WiFi SSID: " + String(params->wifiSSID) + "\n");  
                                                    #endif

  stopNetworkTask();  // Ensure any existing network task is stopped
  OledEnergyDisplay::showMonitorLine("Join: " + String(params->wifiSSID));

                                                    #ifdef DEBUG
                                                    Serial.println("wifiConnectionTask: Connecting to WiFi SSID: " + String(params->wifiSSID) + " ... \n");
                                                    #endif 

  // Disconnect if already connected
  if (WiFi.status() == WL_CONNECTED) {
    WiFi.disconnect();
    vTaskDelay(pdMS_TO_TICKS(1000));  // Give some time to disconnect
  }

  // Connect to WiFi
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  WiFi.begin(params->wifiSSID, params->wifiPassword);

  uint8_t connectResult = WiFi.waitForConnectResult(10000);
  if (connectResult != WL_CONNECTED && WiFi.status() != WL_CONNECTED) {
    portENTER_CRITICAL(&wifiFailureMux);
    bool reachedResetThreshold = false;
    if (consecutiveWifiConnectionFailures < WIFI_FAILURES_BEFORE_HARD_RESET) {
      ++consecutiveWifiConnectionFailures;
      reachedResetThreshold = consecutiveWifiConnectionFailures == WIFI_FAILURES_BEFORE_HARD_RESET;
    }
    portEXIT_CRITICAL(&wifiFailureMux);
    OledEnergyDisplay::showMonitorLine("WiFi conn fail" + String(connectResult));
    OledEnergyDisplay::showMonitorLine("WiFi status: " + String(WiFi.status()));
    if (reachedResetThreshold) {
      OledEnergyDisplay::showMonitorLine("WiFi reset pending");
      const uint64_t uptimeMs = static_cast<uint64_t>(esp_timer_get_time() / 1000);
      if (uptimeMs < HARD_RESET_BOOT_DELAY_MS) {
        const uint32_t remainingMinutes =
            static_cast<uint32_t>((HARD_RESET_BOOT_DELAY_MS - uptimeMs + 59999) / 60000);
        OledEnergyDisplay::showMonitorLine("Boot wait: " + String(remainingMinutes) + "m");
      }
    }
                                                    #ifdef DEBUG
                                                    Serial.println("\nWifiConnectionTask: WiFi connection failed. waitForConnectResult: " + String(connectResult) + ", WiFi status: " + String(WiFi.status()) + "\n");
                                                    #endif
    // Connection failed, clean up and exit task
    wifiConnectionTaskHandle = nullptr;
    vTaskDelete(NULL); // Delete this task
    return;
  }

  portENTER_CRITICAL(&wifiFailureMux);
  consecutiveWifiConnectionFailures = 0;
  portEXIT_CRITICAL(&wifiFailureMux);
  vTaskDelay(pdMS_TO_TICKS(1000));  // Give some time to settle WiFi connection
  OledEnergyDisplay::showMonitorLine("WiFi connected");
  OledEnergyDisplay::showMonitorLine("IP: " + WiFi.localIP().toString());

                                                  #ifdef DEBUG
                                                  Serial.println("\nwifiConnectionTask: WiFi connected successfully.");
                                                  Serial.print("\nWiFi connected. IP address: ");
                                                  Serial.println(WiFi.localIP());
                                                  #endif

  configureTime();

  // Create the network task
  xTaskCreatePinnedToCore(
    networkTask,
    "NetworkTask",
    NETWORK_TASK_STACK_SIZE,
    params,
    kNetworkTaskPriority,
    &networkTaskHandle,
    kNetworkTaskCore
  );

                                                  #ifdef STACK_WATERMARK
                                                  gWifiConnTaskStackHighWater = uxTaskGetStackHighWaterMark(nullptr);
                                                  #endif

    // Delete this initialization task as it's no longer needed
  wifiConnectionTaskHandle = nullptr;
  vTaskDelete(NULL);
}

bool startNetworkTask(TaskParams_t* params) {

                                                  #ifdef DEBUG
                                                  // Debug: Print initialized parameters
                                                  Serial.println("\nstartNetworkTask: WiFi SSID: " + String(params->wifiSSID) + "\n");
                                                  #endif

  

  if (wifiConnectionTaskHandle != nullptr) {
    // WiFi connection task is already running
    return false;
  }

  if (isWiFiConnectionActive()) {
    return false;
  }

  // Create the WiFi connection task
  xTaskCreatePinnedToCore(
    wifiConnectionTask,
    "WiFiConnTask",
    WIFI_CONNECTION_TASK_STACK_SIZE,
    params,
    2,  // Higher priority to ensure WiFi connects first
    &wifiConnectionTaskHandle,  // Store the handle to avoid multiple instances
    kNetworkTaskCore
  );
  return true;
}

void stopNetworkTask() {
  if (networkTaskHandle != nullptr) {
    vTaskDelete(networkTaskHandle);
    networkTaskHandle = nullptr;
  }
}

bool isWifiReconnectNeeded() {
  wl_status_t status = WiFi.status();
  return !isWiFiConnectionActive() && status != WL_NO_SHIELD;
}

uint32_t getConsecutiveWifiConnectionFailures() {
  const bool connected = WiFi.status() == WL_CONNECTED;
  portENTER_CRITICAL(&wifiFailureMux);
  if (connected) {
    consecutiveWifiConnectionFailures = 0;
  }
  const uint32_t failures = consecutiveWifiConnectionFailures;
  portEXIT_CRITICAL(&wifiFailureMux);
  return failures;
}
