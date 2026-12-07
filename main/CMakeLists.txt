idf_component_register(
    SRCS "main.c" "wifi.c" "signaling.c" "sdp.c" "webrtc.c" "video.c" "audio.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES esp_driver_gpio esp_driver_i2c esp_driver_i2s esp_event esp_http_server
                  esp_netif esp_timer esp_wifi json nvs_flash
)
