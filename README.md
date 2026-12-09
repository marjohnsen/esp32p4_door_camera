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
| `VIDEO_FPS_NUMERATOR`, `VIDEO_FPS_DENOMINATOR` | Nominal capture rate. 45/2 takes every second frame of the 45 fps sensor mode |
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
| `video.c` | CSI/ISP capture through V4L2, native P4 H.264 encoder and buffer ownership |
| `peer_transport.c` | Serializes SRTP protection and paces outgoing H.264 datagrams and repairs |
| `audio.c` | INMP441 microphone, ES8311 speaker, G.711, echo suppression |

- go2rtc always sends the offer. Each offer starts a new session and replaces the current
  session. go2rtc closes the WebSocket when the session is ready.
- go2rtc offers three media sections: video, microphone audio and talkback audio.
  `esp_peer` supports one audio section. `sdp.c` gives `esp_peer` one audio section for
  the two directions, and writes the answer with the three sections that go2rtc requires.
- The session stops when go2rtc closes it, or after approximately 30 seconds without a
  reply from go2rtc.
- The ISP writes packed YUV420 into two CSI buffers in PSRAM. The P4 hardware
  encoder reads the dequeued buffer directly. The capture task returns it to CSI
  as soon as the encoder finishes. Two aligned H.264 buffers let the encoder
  write the next picture while the sender paces the previous one. If both
  buffers are busy, capture returns the raw frame to CSI before encoding,
  preserving the decoder's reference chain.
- A fresh encoder starts each session with SPS, PPS and IDR. It repeats them
  every GOP and on negotiated RTCP PLI feedback. Requests are coalesced for
  250 ms. A local send failure triggers an independent picture before the next
  predicted frame. The 90 kHz RTP video clock follows monotonic capture-dequeue
  time. The CSI driver leaves the V4L2 hardware timestamp empty.
- Video UDP writes are paced at 8 Mbit/s with two datagrams of initial credit.
  PCMA and signaling bypass the video pacer. SRTP and SRTCP protection share a
  short mutex because the locked libSRTP clones share cipher and HMAC state.
  Generic NACK reuses the peer's encrypted packet history, with two retries per
  packet and a repair budget of one quarter of the encoder target bitrate.
- The build applies source patches to copies of the locked dependencies.
  The hardware encoder's frame-level feedback uses the latest picture size and
  bounded bitrate debt to select the next QP. ESP-Hosted gives each bulk SDIO
  aggregate a 65 ms credit wait budget. The C6 can hold both receive descriptors
  while submitting Wi-Fi frames. The original 12 ms budget discarded the
  aggregate after the UDP sender had already returned success.
- The ten-second logs report capture delivery, skipped raw frames, encoder time,
  dequeue-to-UDP age, retransmissions and SDIO aggregate credit timeouts.
  A socket write measures handoff to the P4 stack. Receiver timing includes
  Wi-Fi and the go2rtc relay.
- The amplifier is only on while audio plays.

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

### Physical board measurements

The OV5647 used 1280×960 RAW10 binning, the encoder used a 2 Mbit/s target and
QP limits 10–45, and both ESP-Hosted processors reported version 3.1.0. For
isolation, a temporary firmware captured 90 consecutive encoder outputs before
RTP. All 90 decoded with FFmpeg's strict error handling. The raw sample
contained a 145 KB predicted frame. The slice QP repeatedly swung from the
low twenties to 45. With corrected rate control, the predicted frames in a
60-second stationary-scene run had a 16.1 KB median and an 18.3 KB maximum.

| Measurement through camera-side go2rtc 1.10.0 | Original stream, 40 s | Updated stream, 150 s |
| --- | ---: | ---: |
| Delivered video frames/s | 11.59 | 14.33 |
| Missing original RTP sequences | 71 of 6,580 | 0 of 29,228 |
| Frame arrival gap, median / p95 / p99 | 78 / 158 / 210 ms | 70 / 87 / 91 ms |
| Longest frame arrival gap | 269 ms | 420 ms |

A separate 135-second recording using the integration's RTSP URL decoded 1,911
frames with FFmpeg in strict mode. Six joins to the preloaded stream received
SPS, PPS and a complete IDR within 0.12–1.06 s of PLAY. The firmware preserved
capture timing through a 246 KB frame by skipping raw frames while the output
buffer was busy. Peak dequeue-to-UDP time for that frame was 277 ms. These
measurements use the local LAN. A separate run saw a 1.53 s arrival gap on
the monitoring workstation with continuous RTP timestamps and sequence numbers,
followed by a burst of delayed frames. Display latency and acoustic quality
were outside these measurements.

With an instrumented P4 withholding SDIO transmit credits for 250 ms, the
driver discarded three aggregates. Capture still dequeued 144 frames in
the affected ten-second window. Two raw frames were skipped and one video
send failed. The receiver saw a maximum 285 ms arrival gap and subsequently
received complete IDRs. The flashed production firmware excludes the fault.

To check the integration URL with FFmpeg, capture the incoming byte stream and
decode it with strict error handling. A viewer joining a preloaded stream can
see predicted slices until the next SPS/PPS/IDR.

```sh
ffmpeg -rtsp_transport tcp -i 'rtsp://HOST:8554/doorbell?backchannel=1&pkt_size=1300' \
  -t 60 -map 0:v:0 -c copy capture.h264
ffmpeg -v warning -xerror -err_detect explode -i capture.h264 -f null -
```

For a repeatable packet-loss test, use the independent WebRTC receiver in
[`test/srtp_probe.py`](test/srtp_probe.py). Its header lists the Python versions,
dependencies and invocation. It drops selected ciphertext packets, records
actual NACK requests and checks whether the returned sequence authenticates.
The probe takes the camera's single peer slot during the test.

## Troubleshooting

| Symptom | Cause and correction |
| --- | --- |
| Boot stops with a chip revision error | See [Build and flash](#build-and-flash) |
| Wi-Fi does not start, RPC timeouts in the log | The firmware of the ESP32-C6 is too old for the `esp_hosted` version of this project. Update the ESP32-C6 firmware (see the ESP-Hosted documentation), or set a version of `espressif/esp_hosted` in `main/idf_component.yml` that agrees with it |
| `Cannot init the camera` | Camera cable or sensor type. The log of `esp_cam_sensor` shows the sensors that it looked for |
| `The sensor has no mode ...` | `VIDEO_WIDTH` and `VIDEO_HEIGHT` must be a mode from the list in the log |
| Picture stops or lags when there is motion | Compare encoder time, peak dequeue-to-UDP age, SDIO `credit_stall` and receiver sequence gaps. A rising `credit_stall` means the host discarded aggregates while waiting for the C6. |
| The frame rate is lower than the configured capture rate | In low light the sensor increases the exposure time and gives fewer frames. The statistics line in the log shows the frame rate |
| Voice from the door is weak or distorted | `MIC_GAIN_DB` |
| The person at the door is not audible while you speak | Decrease `ECHO_DUCK_DB`, or increase `ECHO_DUCK_THRESHOLD` |
