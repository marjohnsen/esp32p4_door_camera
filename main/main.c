// ESP32-P4 door camera: H.264 video and two-way G.711 audio over WebRTC for
// go2rtc and Home Assistant. See settings.h for the tuning parameters.

#include "driver/i2c_master.h"
#include "esp_err.h"
#include "nvs_flash.h"
#include "audio.h"
#include "settings.h"
#include "video.h"
#include "webrtc.h"
#include "wifi.h"

static void media_start(void)
{
    video_start();
    audio_send_enable(true);
}

static void media_stop(void)
{
    audio_send_enable(false);
    video_stop();
}

void app_main(void)
{
    // Wi-Fi keeps its calibration data in NVS.
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // The camera sensor and the speaker codec are on the same I2C bus.
    i2c_master_bus_handle_t i2c_bus = NULL;
    const i2c_master_bus_config_t i2c_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = PIN_I2C_SDA,
        .scl_io_num = PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .flags.enable_internal_pullup = true,
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_cfg, &i2c_bus));

    ESP_ERROR_CHECK(audio_init(i2c_bus));
    ESP_ERROR_CHECK(video_init(i2c_bus));
    ESP_ERROR_CHECK(wifi_start());

    const webrtc_media_t media = {
        .start = media_start,
        .stop = media_stop,
        .play_audio = audio_play,
    };
    ESP_ERROR_CHECK(webrtc_start(&media));
}
