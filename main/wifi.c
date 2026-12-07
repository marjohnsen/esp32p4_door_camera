#include "wifi.h"

#include <string.h>
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "settings.h"

#if __has_include("secrets.h")
#include "secrets.h"
#else
#error "Copy main/secrets.example.h to main/secrets.h and enter your Wi-Fi credentials"
#endif

static const char *TAG = "wifi";

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "Disconnected, connecting again");
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = data;
        ESP_LOGI(TAG, "Connected. go2rtc source: webrtc:ws://" IPSTR ":%d/api/ws", IP2STR(&event->ip_info.ip),
                 SIGNALING_PORT);
    }
}

esp_err_t wifi_start(void)
{
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "Cannot init the network stack");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "Cannot create the event loop");
    esp_netif_t *netif = esp_netif_create_default_wifi_sta();
    ESP_RETURN_ON_FALSE(netif, ESP_FAIL, TAG, "Cannot create the network interface");
    esp_netif_set_hostname(netif, DEVICE_HOSTNAME);

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init_cfg), TAG, "Cannot init Wi-Fi. Check the firmware of the ESP32-C6");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL), TAG, "");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL), TAG, "");

    wifi_config_t wifi_cfg = { 0 };
    strlcpy((char *)wifi_cfg.sta.ssid, WIFI_SSID, sizeof(wifi_cfg.sta.ssid));
    strlcpy((char *)wifi_cfg.sta.password, WIFI_PASSWORD, sizeof(wifi_cfg.sta.password));
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "Cannot set the Wi-Fi mode");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg), TAG, "Cannot set the Wi-Fi configuration");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "Cannot start Wi-Fi");
    // Power save adds delay to audio and video.
    return esp_wifi_set_ps(WIFI_PS_NONE);
}
