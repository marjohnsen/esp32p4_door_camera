// Wi-Fi station. The ESP32-P4 has no radio: the ESP32-C6 on the board is used
// through esp_wifi_remote, with the same API as esp_wifi.
#pragma once

#include "esp_err.h"

// Connects to the network from secrets.h and reconnects when the connection
// is lost. Does not wait for the connection.
esp_err_t wifi_start(void);
