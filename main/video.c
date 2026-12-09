#include "video.h"

#include "esp_check.h"
#include "esp_h264_alloc.h"
#include "esp_h264_enc_single_hw.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_video_device.h"
#include "esp_video_init.h"
#include "esp_video_ioctl.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "linux/videodev2.h"
#include "settings.h"
#include "webrtc.h"
#include <fcntl.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/time.h>

#define CAM_BUFFERS 2
#define ENCODED_BUFFERS 2
#define MIN_REFRESH_INTERVAL_MS 250

_Static_assert(VIDEO_BITRATE_KBPS >= 25 && VIDEO_BITRATE_KBPS <= 25000,
               "VIDEO_BITRATE_KBPS must be 25 to 25000");
_Static_assert(VIDEO_QP_MIN >= 0 && VIDEO_QP_MIN <= VIDEO_QP_MAX &&
                   VIDEO_QP_MAX <= 51,
               "VIDEO_QP_MIN and VIDEO_QP_MAX must be 0 to 51, and "
               "VIDEO_QP_MIN must not be larger than VIDEO_QP_MAX");
_Static_assert(VIDEO_FPS_DENOMINATOR > 0 && VIDEO_FPS_NUMERATOR >= VIDEO_FPS_DENOMINATOR &&
                   VIDEO_FPS_NUMERATOR <= 255U * VIDEO_FPS_DENOMINATOR && VIDEO_KEYFRAME_SECONDS >= 1,
               "Invalid video frame rate or keyframe interval");

#define IOCTL_OR_FAIL(fd, cmd, arg, msg)                                       \
  ESP_RETURN_ON_FALSE(ioctl(fd, cmd, arg) == 0, ESP_FAIL, TAG, msg)

static const char *TAG = "video";

static int s_cam_fd = -1;
static uint8_t *s_cam_buf[CAM_BUFFERS]; // Raw frames of the camera
static esp_h264_enc_handle_t s_encoder;
static esp_h264_enc_param_hw_handle_t s_params;
static esp_h264_enc_out_frame_t s_outputs[ENCODED_BUFFERS];
static struct v4l2_fract s_frame_period;
static QueueHandle_t s_free_outputs;
static QueueHandle_t s_ready_outputs;
static atomic_bool s_refresh_requested;
// Accessed only by the capture task.
static bool s_encoder_needs_idr;
static uint32_t s_last_idr_ms;
static TaskHandle_t s_task;
static SemaphoreHandle_t s_stopped;
static atomic_bool s_run;

static esp_err_t set_control(int fd, uint32_t ctrl_class, uint32_t id,
                             int32_t value) {
  struct v4l2_ext_control control = {.id = id, .value = value};
  struct v4l2_ext_controls controls = {
      .ctrl_class = ctrl_class, .count = 1, .controls = &control};
  return ioctl(fd, VIDIOC_S_EXT_CTRLS, &controls) == 0 ? ESP_OK : ESP_FAIL;
}

static esp_err_t set_format(int fd, uint32_t type, uint32_t pixelformat) {
  struct v4l2_format format = {
      .type = type,
      .fmt.pix = {.width = VIDEO_WIDTH,
                  .height = VIDEO_HEIGHT,
                  .pixelformat = pixelformat},
  };
  return ioctl(fd, VIDIOC_S_FMT, &format) == 0 ? ESP_OK : ESP_FAIL;
}

static esp_err_t set_frame_rate(int fd, uint32_t type, struct v4l2_fract period) {
  struct v4l2_streamparm parm = {
      .type = type,
      .parm.capture = {.capability = V4L2_CAP_TIMEPERFRAME,
                       .timeperframe = period},
  };
  return ioctl(fd, VIDIOC_S_PARM, &parm) == 0 ? ESP_OK : ESP_FAIL;
}

// Allocates `count` driver buffers and maps them into buffers[].
static esp_err_t map_buffers(int fd, uint32_t type, uint8_t **buffers,
                             uint32_t count) {
  struct v4l2_requestbuffers req = {
      .count = count, .type = type, .memory = V4L2_MEMORY_MMAP};
  IOCTL_OR_FAIL(fd, VIDIOC_REQBUFS, &req, "Cannot request buffers");
  for (uint32_t i = 0; i < count; i++) {
    struct v4l2_buffer buf = {
        .type = type, .memory = V4L2_MEMORY_MMAP, .index = i};
    IOCTL_OR_FAIL(fd, VIDIOC_QUERYBUF, &buf, "Cannot query a buffer");
    buffers[i] = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                      buf.m.offset);
    ESP_RETURN_ON_FALSE(buffers[i] != MAP_FAILED, ESP_ERR_NO_MEM, TAG,
                        "Cannot map a buffer");
  }
  return ESP_OK;
}

// Selects the sensor mode with the resolution from settings.h.
static esp_err_t select_sensor_mode(uint32_t *sensor_fps) {
  esp_cam_sensor_format_t mode = {0};
  struct v4l2_sensor_format_enum item = {0};

  // No change is necessary if the default mode of the sensor is the correct
  // one.
  IOCTL_OR_FAIL(s_cam_fd, VIDIOC_G_SENSOR_FMT, &mode,
                "Cannot get the sensor mode");
  while (mode.width != VIDEO_WIDTH || mode.height != VIDEO_HEIGHT) {
    if (ioctl(s_cam_fd, VIDIOC_ENUM_SENSOR_FMT, &item) != 0) {
      ESP_LOGE(
          TAG,
          "The sensor has no mode %dx%d. Use a resolution from the list above, "
          "or enable the mode in sdkconfig.defaults",
          VIDEO_WIDTH, VIDEO_HEIGHT);
      return ESP_ERR_NOT_SUPPORTED;
    }
    mode = item.format;
    item.index++;
    ESP_LOGI(TAG, "Sensor mode: %ux%u, %u fps", mode.width, mode.height,
             mode.fps);
    if (mode.width == VIDEO_WIDTH && mode.height == VIDEO_HEIGHT) {
      IOCTL_OR_FAIL(s_cam_fd, VIDIOC_S_SENSOR_FMT, &mode,
                    "Cannot set the sensor mode");
    }
  }
  *sensor_fps = mode.fps;
  return ESP_OK;
}

static esp_err_t camera_open(void) {
  uint32_t sensor_fps = 0;

  s_cam_fd = open(ESP_VIDEO_MIPI_CSI_DEVICE_NAME, O_RDONLY);
  ESP_RETURN_ON_FALSE(s_cam_fd >= 0, ESP_FAIL, TAG, "Cannot open the camera");
  ESP_RETURN_ON_ERROR(select_sensor_mode(&sensor_fps), TAG,
                      "Cannot select the sensor mode");
  ESP_RETURN_ON_ERROR(
      set_format(s_cam_fd, V4L2_BUF_TYPE_VIDEO_CAPTURE, V4L2_PIX_FMT_YUV420),
      TAG, "Cannot set the camera format");

  s_frame_period = (struct v4l2_fract){.numerator = VIDEO_FPS_DENOMINATOR,
                                       .denominator = VIDEO_FPS_NUMERATOR};
  // Preserve the previous round-down behavior for whole-fps requests.
  if (VIDEO_FPS_DENOMINATOR == 1) {
    uint32_t fps = VIDEO_FPS_NUMERATOR < sensor_fps ? VIDEO_FPS_NUMERATOR : sensor_fps;
    while (sensor_fps % fps != 0) {
      --fps;
    }
    s_frame_period.denominator = fps;
  }
  ESP_RETURN_ON_ERROR(
      set_frame_rate(s_cam_fd, V4L2_BUF_TYPE_VIDEO_CAPTURE, s_frame_period), TAG,
      "Requested frame interval is not a whole number of sensor periods");

  if (VIDEO_FLIP_VERTICAL && set_control(s_cam_fd, V4L2_CTRL_CLASS_USER,
                                         V4L2_CID_VFLIP, 1) != ESP_OK) {
    ESP_LOGW(TAG, "The sensor does not support vertical flip");
  }
  if (VIDEO_FLIP_HORIZONTAL && set_control(s_cam_fd, V4L2_CTRL_CLASS_USER,
                                           V4L2_CID_HFLIP, 1) != ESP_OK) {
    ESP_LOGW(TAG, "The sensor does not support horizontal flip");
  }

  // A timeout lets video_stop() finish also when the camera gives no frames.
  struct timeval timeout = {.tv_sec = 1};
  IOCTL_OR_FAIL(s_cam_fd, VIDIOC_S_DQBUF_TIMEOUT, &timeout,
                "Cannot set the camera timeout");
  return map_buffers(s_cam_fd, V4L2_BUF_TYPE_VIDEO_CAPTURE, s_cam_buf,
                     CAM_BUFFERS);
}

static esp_err_t encoder_open(void) {
  uint32_t frames = s_frame_period.denominator * VIDEO_KEYFRAME_SECONDS;
  uint32_t gop = (frames + s_frame_period.numerator / 2) / s_frame_period.numerator;
  const esp_h264_enc_cfg_hw_t encoder_config = {
      .pic_type = ESP_H264_RAW_FMT_O_UYY_E_VYY,
      .res = {.width = VIDEO_WIDTH, .height = VIDEO_HEIGHT},
      .fps = video_frame_rate(), .gop = gop > 120 ? 120 : gop,
      .rc = {.bitrate = VIDEO_BITRATE_KBPS * 1000,
             .qp_min = VIDEO_QP_MIN, .qp_max = VIDEO_QP_MAX},
  };
  if (esp_h264_enc_hw_new(&encoder_config, &s_encoder) != ESP_H264_ERR_OK) {
    return ESP_FAIL;
  }
  if (esp_h264_enc_hw_get_param_hd(s_encoder, &s_params) != ESP_H264_ERR_OK ||
      esp_h264_enc_open(s_encoder) != ESP_H264_ERR_OK) {
    esp_h264_enc_del(s_encoder);
    return ESP_FAIL;
  }
  return ESP_OK;
}

static esp_err_t camera_start(void) {
  int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  for (uint32_t i = 0; i < CAM_BUFFERS; i++) {
    struct v4l2_buffer buf = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
                              .memory = V4L2_MEMORY_MMAP,
                              .index = i};
    IOCTL_OR_FAIL(s_cam_fd, VIDIOC_QBUF, &buf, "Cannot queue a camera buffer");
  }
  IOCTL_OR_FAIL(s_cam_fd, VIDIOC_STREAMON, &type, "Cannot start the camera");
  return ESP_OK;
}

// Output pointers move between capture and sender in encode order.
static void sender_task(void *arg) {
  bool need_idr = true;
  for (;;) {
    esp_h264_enc_out_frame_t *output;
    xQueueReceive(s_ready_outputs, &output, portMAX_DELAY);
    if (s_run && (!need_idr || output->frame_type == ESP_H264_FRAME_TYPE_IDR)) {
      need_idr = !webrtc_send_video(output->raw_data.buffer, output->length,
                                    output->pts);
      if (need_idr) {
        // Suppress dependent pictures already encoded ahead of the failure.
        video_request_keyframe();
      }
    }
    xQueueSend(s_free_outputs, &output, portMAX_DELAY);
  }
}

typedef struct {
  int64_t window_us;
  int64_t prev_capture_us;
  uint32_t captured, busy, encoded, incomplete, max_gap_us, max_encode_us;
} capture_stats_t;

// Called with exclusive ownership of the output buffer.
static bool encode_frame(const struct v4l2_buffer *cam, uint32_t pts_ms,
                         esp_h264_enc_out_frame_t *output) {
  bool can_refresh = pts_ms - s_last_idr_ms >= MIN_REFRESH_INTERVAL_MS;
  if (s_encoder_needs_idr && !can_refresh) {
    return false;
  }
  if (can_refresh && (atomic_exchange(&s_refresh_requested, false) ||
                      s_encoder_needs_idr)) {
    esp_h264_enc_force_idr(&s_params->base);
  }
  esp_h264_enc_in_frame_t input = {
      .raw_data = {.buffer = s_cam_buf[cam->index], .len = cam->bytesused},
      .pts = pts_ms};
  esp_h264_err_t ret = esp_h264_enc_process(s_encoder, &input, output);
  if (ret != ESP_H264_ERR_OK || !output->length) {
    ESP_LOGW(TAG, "Encoder error %d, requesting an IDR", ret);
    s_encoder_needs_idr = true;
    return false;
  }
  if (output->frame_type == ESP_H264_FRAME_TYPE_IDR) {
    s_last_idr_ms = pts_ms;
    s_encoder_needs_idr = false;
  }
  return !s_encoder_needs_idr;
}

static bool process_frame(capture_stats_t *stats) {
  struct v4l2_buffer cam = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
                            .memory = V4L2_MEMORY_MMAP};
  if (ioctl(s_cam_fd, VIDIOC_DQBUF, &cam) != 0) {
    ESP_LOGW(TAG, "No frame from the camera");
    return true;
  }
  // esp_video 2.6 does not fill v4l2_buffer.timestamp. Sample the
  // monotonic clock on dequeue, before any encoder or network work.
  int64_t now_us = esp_timer_get_time();
  uint32_t pts_ms = now_us / 1000;
  if (stats->prev_capture_us) {
    uint32_t gap = now_us - stats->prev_capture_us;
    if (gap > stats->max_gap_us) {
      stats->max_gap_us = gap;
    }
  }
  stats->prev_capture_us = now_us;
  stats->captured++;

  esp_h264_enc_out_frame_t *output;
  bool ready = false;
  if (cam.index >= CAM_BUFFERS || cam.bytesused != VIDEO_WIDTH * VIDEO_HEIGHT * 3 / 2) {
    stats->incomplete++;
  } else if (xQueueReceive(s_free_outputs, &output, 0) == pdTRUE) {
    ready = encode_frame(&cam, pts_ms, output);
    uint32_t elapsed = esp_timer_get_time() - now_us;
    if (elapsed > stats->max_encode_us) {
      stats->max_encode_us = elapsed;
    }
    if (!ready) {
      xQueueSend(s_free_outputs, &output, portMAX_DELAY);
    }
  } else {
    stats->busy++;
  }
  // The encoder has finished consuming the raw buffer. CSI can reuse it
  // immediately, even while the sender is still pacing this access unit.
  bool queued = ioctl(s_cam_fd, VIDIOC_QBUF, &cam) == 0;
  if (ready) {
    stats->encoded++;
    xQueueSend(s_ready_outputs, &output, portMAX_DELAY);
  }
  if (now_us - stats->window_us >= 10000000) {
    ESP_LOGI(TAG, "10 s: dequeued %u, encoder output busy %u, encoded %u, incomplete %u, "
                  "max dequeue gap %u ms, max encode %u ms",
             stats->captured, stats->busy, stats->encoded, stats->incomplete,
             stats->max_gap_us / 1000, stats->max_encode_us / 1000);
    *stats = (capture_stats_t){.window_us = now_us, .prev_capture_us = now_us};
  }
  if (!queued) {
    ESP_LOGE(TAG, "Cannot return CSI buffer %u", (unsigned)cam.index);
  }
  return queued;
}

static void video_task(void *arg) {
  while (true) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    atomic_store(&s_refresh_requested, false);
    s_encoder_needs_idr = false;
    s_last_idr_ms = 0;
    if (encoder_open() == ESP_OK) {
      for (size_t i = 0; i < ENCODED_BUFFERS; ++i) {
        esp_h264_enc_out_frame_t *output = &s_outputs[i];
        xQueueSend(s_free_outputs, &output, portMAX_DELAY);
      }
      if (camera_start() == ESP_OK) {
        capture_stats_t stats = {.window_us = esp_timer_get_time()};
        while (s_run && process_frame(&stats)) {
        }
      }
      int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
      ioctl(s_cam_fd, VIDIOC_STREAMOFF, &type);
      // Collect all outputs before the next session can reuse them.
      for (size_t i = 0; i < ENCODED_BUFFERS; ++i) {
        esp_h264_enc_out_frame_t *output;
        xQueueReceive(s_free_outputs, &output, portMAX_DELAY);
      }
      esp_h264_enc_close(s_encoder);
      esp_h264_enc_del(s_encoder);
    } else {
      ESP_LOGE(TAG, "Cannot open the hardware H.264 encoder");
    }
    xSemaphoreGive(s_stopped);
  }
}

uint32_t video_frame_rate(void) {
  return (s_frame_period.denominator + s_frame_period.numerator / 2) /
         s_frame_period.numerator;
}

void video_request_keyframe(void) { atomic_store(&s_refresh_requested, true); }

void video_start(void) {
  s_run = true;
  xTaskNotifyGive(s_task);
}

void video_stop(void) {
  if (s_run) {
    s_run = false;
    xSemaphoreTake(s_stopped, portMAX_DELAY);
  }
}

esp_err_t video_init(i2c_master_bus_handle_t i2c_bus) {
  const esp_video_init_csi_config_t csi_config = {
      .sccb_config = {.init_sccb = false,
                      .i2c_handle = i2c_bus,
                      .freq = 100000},
      .reset_pin = -1,
      .pwdn_pin = -1,
  };
  const esp_video_init_config_t config = {.csi = &csi_config};
  ESP_RETURN_ON_ERROR(esp_video_init(&config), TAG,
                      "Cannot init the camera. Check the camera cable");
  ESP_RETURN_ON_ERROR(camera_open(), TAG, "Camera setup failed");
  for (size_t i = 0; i < ENCODED_BUFFERS; ++i) {
    esp_h264_enc_out_frame_t *output = &s_outputs[i];
    output->raw_data.buffer = esp_h264_aligned_malloc(
        64, 1, VIDEO_WIDTH * VIDEO_HEIGHT * 3 / 2, &output->raw_data.len,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ESP_RETURN_ON_FALSE(output->raw_data.buffer, ESP_ERR_NO_MEM, TAG,
                        "Cannot allocate the H.264 output buffer");
  }
  ESP_LOGI(TAG, "%dx%d, %u/%u fps, %d kbit/s", VIDEO_WIDTH, VIDEO_HEIGHT,
           (unsigned)s_frame_period.denominator, (unsigned)s_frame_period.numerator,
           VIDEO_BITRATE_KBPS);

  s_stopped = xSemaphoreCreateBinary();
  s_free_outputs = xQueueCreate(ENCODED_BUFFERS, sizeof(esp_h264_enc_out_frame_t *));
  s_ready_outputs = xQueueCreate(ENCODED_BUFFERS, sizeof(esp_h264_enc_out_frame_t *));
  ESP_RETURN_ON_FALSE(s_stopped && s_free_outputs && s_ready_outputs,
                      ESP_ERR_NO_MEM, TAG, "Cannot create video queues or semaphore");
  ESP_RETURN_ON_FALSE(
      xTaskCreate(sender_task, "video_tx", 6 * 1024, NULL, 9, NULL) ==
          pdPASS &&
          xTaskCreatePinnedToCore(video_task, "video", 8 * 1024, NULL, 10,
                                  &s_task, 0) == pdPASS,
      ESP_ERR_NO_MEM, TAG, "Cannot create video tasks");
  return ESP_OK;
}
