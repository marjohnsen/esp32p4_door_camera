# ESP32-P4 door camera

Firmware for a door camera with an ESP32-P4: H.264 video, microphone audio and talkback
audio over WebRTC. [go2rtc](https://github.com/AlexxIT/go2rtc) connects to the camera, and
Home Assistant shows the stream with the `esp32p4_door_camera` integration.

The firmware has no web page, no player and no configuration interface. It only captures,
encodes and sends media. go2rtc and Home Assistant do all other tasks.

```text
 ESP32-P4 (this firmware)                    go2rtc                     Home Assistant
 H.264 + PCMA microphone  ---- WebRTC ---->  stream "doorbell"  <-----  esp32p4_door_camera
 PCMA speaker             <--- WebRTC -----  webrtc:ws://ESP/api/ws      integration
```

## Hardware

| Part | Type |
| --- | --- |
| Board | Waveshare ESP32-P4-WIFI6 (ESP32-P4 with ESP32-C6 for Wi-Fi) |
| Camera | Raspberry Pi camera with OV5647 sensor, on the MIPI CSI connector |
| Speaker | 8 ohm speaker on the speaker connector of the board (ES8311 codec and amplifier) |
| Microphone | INMP441, see the table below. The microphone of the board is not used |

| INMP441 | ESP32-P4 |
| --- | --- |
| VDD | 3V3 |
| GND | GND |
| L/R | GND |
| SCK | GPIO 20 |
| WS | GPIO 21 |
| SD | GPIO 22 |

All pins are in `main/settings.h`.

## Build and flash

1. Install ESP-IDF v5.5 (tested with v5.5.6).
2. Copy `main/secrets.example.h` to `main/secrets.h` and enter the Wi-Fi name and password.
3. Build and flash:

   ```bash
   idf.py build flash monitor
   ```

The log shows the go2rtc source when Wi-Fi is connected:

```text
I (5321) wifi: Connected. go2rtc source: webrtc:ws://192.168.1.50:80/api/ws
```

The build is for ESP32-P4 chip revision 3.x. If the boot log shows that the chip revision
is not supported (revision 0.x or 1.x), add the line `CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y`
to `sdkconfig.defaults`, delete the file `sdkconfig`, and build again.

## go2rtc

Add the camera to the configuration of go2rtc:

```yaml
streams:
  doorbell: webrtc:ws://<ESP32_IP>/api/ws
preload:
  doorbell:
```

Without `preload`, go2rtc connects when the first viewer opens the stream and disconnects
when the last viewer closes it. The camera and the encoder only operate while go2rtc is
connected.

## Settings

All tuning parameters are in [`main/settings.h`](main/settings.h). Change a value, then
build and flash again.

| Parameter | Function |
| --- | --- |
| `VIDEO_WIDTH`, `VIDEO_HEIGHT` | Resolution. Selects the sensor mode |
| `VIDEO_FPS` | Frame rate that is encoded and sent |
| `VIDEO_BITRATE_KBPS` | Bitrate of the H.264 encoder, the primary picture quality parameter |
| `VIDEO_QP_MIN`, `VIDEO_QP_MAX` | Quantizer limits of the H.264 encoder |
| `VIDEO_KEYFRAME_SECONDS` | Time between key frames. A viewer must wait for a key frame |
| `VIDEO_FLIP_VERTICAL`, `VIDEO_FLIP_HORIZONTAL` | Picture orientation |
| `MIC_GAIN_DB` | Microphone gain |
| `MIC_HIGHPASS_HZ` | Microphone high-pass filter, against wind and traffic noise |
| `SPEAKER_VOLUME` | Speaker volume, 0 to 100 |
| `ECHO_DUCK_DB`, `ECHO_DUCK_THRESHOLD`, `ECHO_DUCK_HOLD_MS` | Echo suppression: the microphone level decreases while the speaker plays sound |
| `DEVICE_HOSTNAME`, `SIGNALING_PORT` | Network |
| `PIN_*` | Pins of the board |

The audio codec is G.711 A-law (PCMA), 8 kHz, mono, in the two directions. The Home
Assistant integration and go2rtc use this format without transcoding, thus the codec and
the sample rate are not parameters.

A different camera sensor (for example SC2336) needs a change in `sdkconfig.defaults`:
replace the `CONFIG_CAMERA_OV5647...` lines with the lines for that sensor.

## How it works

| File | Function |
| --- | --- |
| `main.c` | Start sequence |
| `wifi.c` | Wi-Fi station through the ESP32-C6 (`esp_wifi_remote`) |
| `signaling.c` | WebSocket server at `/api/ws` with the signaling messages of go2rtc |
| `sdp.c` | Adapts the SDP offer and answer between go2rtc and `esp_peer` |
| `webrtc.c` | WebRTC session with `esp_peer` |
| `video.c` | Camera and H.264 hardware encoder (V4L2 interface of `esp_video`) |
| `audio.c` | INMP441 microphone, ES8311 speaker, G.711, echo suppression |

- go2rtc always sends the offer. Each offer starts a new session and replaces the current
  session. go2rtc closes the WebSocket when the session is ready.
- go2rtc offers three media sections: video, microphone audio and talkback audio.
  `esp_peer` supports one audio section. `sdp.c` gives `esp_peer` one audio section for
  the two directions, and writes the answer with the three sections that go2rtc requires.
- The session stops when go2rtc closes it, or after approximately 30 seconds without a
  reply from go2rtc.
- The encoder sends the frame directly from the buffer of the camera: no copy of the raw
  picture.
- The amplifier is only on while audio plays.
- The answer does not offer packet retransmission (NACK). On the board, a lost packet
  started a large quantity of retransmissions on the Wi-Fi link, which caused more lost
  packets. A lost packet is repaired by the next key frame.
- While go2rtc is connected, the log shows a statistics line each 10 seconds: sent video
  frames, bitrate, largest frame and send errors.

## Tests

The test of the SDP adaptation and of the G.711 functions runs on the PC:

```bash
cc -Wall -Wextra -I main test/sdp_test.c main/sdp.c -o test/sdp_test && test/sdp_test
```

Its test data are a real offer of go2rtc 1.10.0 and the real answer of `esp_peer` 1.5.8.

What was verified, and how:

| What | How |
| --- | --- |
| The firmware builds for the ESP32-P4 | `idf.py build`, ESP-IDF v5.5.6 |
| SDP adaptation, G.711 | `test/sdp_test` |
| Signaling, session with go2rtc, audio in the two directions, video packets | `signaling.c`, `sdp.c` and `webrtc.c` on an emulated ESP32 (QEMU) with go2rtc 1.10.0 and an RTSP client that uses `?backchannel=1`, as Home Assistant does |
| The check of the Home Assistant integration finds the talkback channel | `async_has_talkback()` of the integration with the same setup |
| New offer during a session, go2rtc stops during a session or during the handshake, 100 sessions in sequence | Same setup |

Not verified, because no hardware was available:

- Camera, H.264 encoder, microphone, speaker and Wi-Fi on the Waveshare board
  (`video.c`, `audio.c`, `wifi.c`). The code builds, but it was not run.
- Picture quality, sound quality and the default values in `settings.h`.
- Echo suppression with a real speaker and microphone.
- The pins of the board on real hardware. The values agree with the Waveshare
  `esp32_p4_platform` board support package, which the ESP32-P4-WIFI6 documentation
  refers to.

## Troubleshooting

| Symptom | Cause and correction |
| --- | --- |
| Boot stops with a chip revision error | See [Build and flash](#build-and-flash) |
| Wi-Fi does not start, RPC timeouts in the log | The firmware of the ESP32-C6 is too old for the `esp_hosted` version of this project. Update the ESP32-C6 firmware (see the ESP-Hosted documentation), or set a version of `espressif/esp_hosted` in `main/idf_component.yml` that agrees with it |
| `Cannot init the camera` | Camera cable or sensor type. The log of `esp_cam_sensor` shows the sensors that it looked for |
| `The sensor has no mode ...` | `VIDEO_WIDTH` and `VIDEO_HEIGHT` must be a mode from the list in the log |
| Picture stops or lags when there is motion | Examine the Wi-Fi signal first: `ping` to the camera must show no loss and a few ms. `SDIO aggr: no slave credits` in the log shows that the ESP32-C6 cannot send the data. Then decrease `VIDEO_BITRATE_KBPS` or the resolution |
| The frame rate is lower than `VIDEO_FPS` | In low light the sensor increases the exposure time and gives fewer frames. The statistics line in the log shows the frame rate |
| Voice from the door is weak or distorted | `MIC_GAIN_DB` |
| The person at the door is not audible while you speak | Decrease `ECHO_DUCK_DB`, or increase `ECHO_DUCK_THRESHOLD` |
