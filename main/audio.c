#include "audio.h"

#include <math.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "es8311_codec.h"
#include "esp_check.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "g711.h"
#include "settings.h"
#include "webrtc.h"

#define SAMPLE_RATE       8000
#define FRAME_SAMPLES     160   // 20 ms
#define FRAME_MS          20
#define SPK_QUEUE_BYTES   3200  // 400 ms of received audio
#define SPK_START_MS      100   // Audio collected before playback starts, absorbs network jitter
#define SPK_IDLE_MS       500   // Time without audio after which the amplifier is set to off

_Static_assert(SPEAKER_VOLUME >= 0 && SPEAKER_VOLUME <= 100, "SPEAKER_VOLUME must be 0 to 100");
_Static_assert(ECHO_DUCK_DB >= 0, "ECHO_DUCK_DB must be 0 or more");
_Static_assert(MIC_HIGHPASS_HZ > 0 && MIC_HIGHPASS_HZ < 1000, "MIC_HIGHPASS_HZ must be 1 to 999");

static const char *TAG = "audio";

static i2s_chan_handle_t      s_mic;
static esp_codec_dev_handle_t s_speaker;
static StreamBufferHandle_t   s_spk_queue;
static volatile bool          s_send;
static volatile uint32_t      s_spk_active_ms;  // Last time at which the speaker played a loud sound

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static float db_to_gain(float db)
{
    return powf(10.0f, db / 20.0f);
}

static void mic_task(void *arg)
{
    static int32_t raw[FRAME_SAMPLES];
    static uint8_t alaw[FRAME_SAMPLES];
    const float gain = db_to_gain(MIC_GAIN_DB);
    const float duck_gain = gain * db_to_gain(-ECHO_DUCK_DB);
    const float highpass = 1.0f - 2.0f * (float)M_PI * MIC_HIGHPASS_HZ / SAMPLE_RATE;
    float prev_in = 0, prev_out = 0, cur_gain = gain;
    bool sending = false;
    uint32_t pts_ms = 0;

    while (true) {
        size_t bytes = 0;
        if (i2s_channel_read(s_mic, raw, sizeof(raw), &bytes, portMAX_DELAY) != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(FRAME_MS));
            continue;
        }
        // The filter always runs, thus its state is correct when sending starts.
        float target = now_ms() - s_spk_active_ms < ECHO_DUCK_HOLD_MS ? duck_gain : gain;
        for (int i = 0; i < FRAME_SAMPLES; i++) {
            // The INMP441 sample is 24 bits, left-aligned in the 32-bit slot.
            float in = (float)(raw[i] >> 8) / 256.0f;
            float out = in - prev_in + highpass * prev_out;
            prev_in = in;
            prev_out = out;
            cur_gain += (target - cur_gain) * 0.01f;  // Change the gain without a click
            out *= cur_gain;
            alaw[i] = g711_alaw_encode(out > 32767.0f ? 32767 : out < -32768.0f ? -32768 : (int16_t)out);
        }
        if (!s_send) {
            sending = false;
            continue;
        }
        if (!sending) {
            sending = true;
            pts_ms = now_ms();
        }
        webrtc_send_audio(alaw, sizeof(alaw), pts_ms);
        pts_ms += FRAME_MS;
    }
}

static void speaker_task(void *arg)
{
    static uint8_t alaw[FRAME_SAMPLES];
    static int16_t pcm[FRAME_SAMPLES];
    bool playing = false;

    while (true) {
        size_t n = xStreamBufferReceive(s_spk_queue, alaw, sizeof(alaw), pdMS_TO_TICKS(SPK_IDLE_MS));
        if (n == 0) {
            if (playing) {
                gpio_set_level(PIN_SPK_AMP_ENABLE, 0);
                playing = false;
            }
            continue;
        }
        if (!playing) {
            gpio_set_level(PIN_SPK_AMP_ENABLE, 1);
            playing = true;
            vTaskDelay(pdMS_TO_TICKS(SPK_START_MS));
        }
        int peak = 0;
        for (size_t i = 0; i < n; i++) {
            pcm[i] = g711_alaw_decode(alaw[i]);
            peak = abs(pcm[i]) > peak ? abs(pcm[i]) : peak;
        }
        if (peak > ECHO_DUCK_THRESHOLD) {
            s_spk_active_ms = now_ms();
        }
        esp_codec_dev_write(s_speaker, pcm, n * sizeof(pcm[0]));
    }
}

void audio_send_enable(bool enable)
{
    s_send = enable;
}

void audio_play(const uint8_t *alaw, size_t size)
{
    xStreamBufferSend(s_spk_queue, alaw, size, 0);
}

static esp_err_t mic_init(void)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    chan_cfg.dma_frame_num = FRAME_SAMPLES;  // One DMA buffer for each audio frame: low delay
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, NULL, &s_mic), TAG, "Cannot create the microphone I2S channel");

    // L/R of the INMP441 is connected to GND, thus the data is in the left slot.
    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = PIN_MIC_SCK,
            .ws = PIN_MIC_WS,
            .dout = I2S_GPIO_UNUSED,
            .din = PIN_MIC_SD,
        },
    };
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_mic, &std_cfg), TAG, "Cannot configure the microphone I2S channel");
    return i2s_channel_enable(s_mic);
}

static esp_err_t speaker_init(i2c_master_bus_handle_t i2c_bus)
{
    // The amplifier is only set to on while audio plays: no noise from the
    // speaker and less power when there is no audio.
    gpio_config_t amp_cfg = {
        .pin_bit_mask = BIT64(PIN_SPK_AMP_ENABLE),
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&amp_cfg), TAG, "Cannot configure the amplifier pin");
    gpio_set_level(PIN_SPK_AMP_ENABLE, 0);

    i2s_chan_handle_t tx = NULL;
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;  // Send silence when no audio is written
    chan_cfg.dma_frame_num = FRAME_SAMPLES;
    chan_cfg.dma_desc_num = 3;   // 60 ms of audio in the driver: low delay
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &tx, NULL), TAG, "Cannot create the speaker I2S channel");
    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = PIN_SPK_MCLK,
            .bclk = PIN_SPK_BCLK,
            .ws = PIN_SPK_WS,
            .dout = PIN_SPK_DOUT,
            .din = I2S_GPIO_UNUSED,
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(tx, &std_cfg), TAG, "Cannot configure the speaker I2S channel");

    audio_codec_i2s_cfg_t i2s_cfg = { .port = I2S_NUM_0, .tx_handle = tx };
    audio_codec_i2c_cfg_t i2c_cfg = { .addr = ES8311_CODEC_DEFAULT_ADDR, .bus_handle = i2c_bus };
    es8311_codec_cfg_t es8311_cfg = {
        .ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg),
        .gpio_if = audio_codec_new_gpio(),
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin = -1,  // The amplifier pin is controlled by speaker_task()
        .use_mclk = true,
    };
    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = es8311_codec_new(&es8311_cfg),
        .data_if = audio_codec_new_i2s_data(&i2s_cfg),
    };
    s_speaker = esp_codec_dev_new(&dev_cfg);
    ESP_RETURN_ON_FALSE(dev_cfg.codec_if && dev_cfg.data_if && s_speaker, ESP_FAIL, TAG, "Cannot create the speaker codec");

    esp_codec_dev_sample_info_t format = {
        .sample_rate = SAMPLE_RATE,
        .channel = 1,
        .bits_per_sample = 16,
    };
    ESP_RETURN_ON_FALSE(esp_codec_dev_open(s_speaker, &format) == ESP_CODEC_DEV_OK, ESP_FAIL, TAG,
                        "Cannot open the speaker codec");
    esp_codec_dev_set_out_vol(s_speaker, SPEAKER_VOLUME);
    return ESP_OK;
}

esp_err_t audio_init(i2c_master_bus_handle_t i2c_bus)
{
    s_spk_queue = xStreamBufferCreate(SPK_QUEUE_BYTES, 1);
    ESP_RETURN_ON_FALSE(s_spk_queue, ESP_ERR_NO_MEM, TAG, "No memory for the speaker queue");
    ESP_RETURN_ON_ERROR(mic_init(), TAG, "Microphone init failed");
    ESP_RETURN_ON_ERROR(speaker_init(i2c_bus), TAG, "Speaker init failed");

    ESP_RETURN_ON_FALSE(xTaskCreate(mic_task, "mic", 6 * 1024, NULL, 15, NULL) == pdPASS &&
                        xTaskCreate(speaker_task, "speaker", 4096, NULL, 15, NULL) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "Cannot create the audio tasks");
    return ESP_OK;
}
