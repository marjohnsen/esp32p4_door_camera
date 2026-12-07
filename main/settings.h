// Tuning parameters of the door camera.
//
// Change a value, then build and flash again. All values are compile-time.
// Wi-Fi credentials are in secrets.h (see secrets.example.h).
#pragma once

// ---------------------------------------------------------------- Video ----

// Sensor resolution. The value must be a mode of the camera sensor.
// OV5647 modes (sensor frame rate): 1920x1080 (30), 1280x960 (45),
// 800x1280 (50), 800x800 (50), 800x640 (50).
#define VIDEO_WIDTH             1920
#define VIDEO_HEIGHT            1080

// Frame rate that is encoded and sent. The driver drops sensor frames, thus
// the value must divide the sensor frame rate (30 -> 30, 15, 10, 6, 5 ...).
// A value that does not divide it is decreased to the nearest value that does.
#define VIDEO_FPS               15

// Target bitrate of the H.264 encoder. Range 25 to 25000 kbit/s.
// This is the primary picture quality parameter.
#define VIDEO_BITRATE_KBPS      2500

// Quantizer limits of the H.264 encoder. Range 0 to 51, low = better picture.
// A lower VIDEO_QP_MAX prevents a blocky picture when there is much motion,
// but the bitrate can then become larger than VIDEO_BITRATE_KBPS.
#define VIDEO_QP_MIN            20
#define VIDEO_QP_MAX            40

// Time between key frames, in seconds. A new viewer must wait for a key
// frame, thus a small value gives a fast stream start. A large value gives
// a better picture for the same bitrate.
#define VIDEO_KEYFRAME_SECONDS  1

// Set to 1 if the camera is installed upside down or shows a mirror image.
#define VIDEO_FLIP_VERTICAL     0
#define VIDEO_FLIP_HORIZONTAL   0

// ---------------------------------------------------------------- Audio ----
// The audio codec is G.711 A-law (PCMA), 8 kHz, mono, in both directions.
// The Home Assistant integration and go2rtc use this format, thus the codec
// and the sample rate are not parameters.

// Microphone (INMP441) gain in dB. Increase the value if the voice is weak,
// decrease it if loud sounds become distorted.
#define MIC_GAIN_DB             30

// Microphone high-pass filter frequency in Hz. The filter removes the DC
// offset of the microphone and low-frequency noise (wind, traffic).
#define MIC_HIGHPASS_HZ         120

// Speaker volume. Range 0 to 100.
#define SPEAKER_VOLUME          80

// Echo suppression. While the speaker plays sound, the microphone signal is
// decreased by this value in dB. Thus the person in Home Assistant does not
// hear an echo of their own voice. Set to 0 to disable.
#define ECHO_DUCK_DB            24

// The speaker signal level (0 to 32767) above which echo suppression
// starts, and the time in ms for which it stays active after the sound stops.
#define ECHO_DUCK_THRESHOLD     1000
#define ECHO_DUCK_HOLD_MS       250

// -------------------------------------------------------------- Network ----

// Host name that the camera reports to the DHCP server.
#define DEVICE_HOSTNAME         "doorcam"

// TCP port of the signaling server. go2rtc connects to
// ws://<address>:<port>/api/ws
#define SIGNALING_PORT          80

// ---------------------------------------------------------------- Board ----
// Waveshare ESP32-P4-WIFI6. Change these values only for different hardware.

// I2C bus of the camera sensor and the ES8311 speaker codec.
#define PIN_I2C_SDA             7
#define PIN_I2C_SCL             8

// I2S bus of the ES8311 speaker codec, and the amplifier enable pin.
#define PIN_SPK_MCLK            13
#define PIN_SPK_BCLK            12
#define PIN_SPK_WS              10
#define PIN_SPK_DOUT            9
#define PIN_SPK_AMP_ENABLE      53

// I2S bus of the INMP441 microphone. L/R of the microphone connects to GND.
#define PIN_MIC_SCK             20
#define PIN_MIC_WS              21
#define PIN_MIC_SD              22
