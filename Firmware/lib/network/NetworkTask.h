#pragma once

#include "../globals/globals.h"

bool startNetworkTask(TaskParams_t* params);
void stopNetworkTask();
bool isWifiReconnectNeeded();
uint32_t getConsecutiveWifiConnectionFailures();
