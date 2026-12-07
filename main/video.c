#include "video.h"

#include <fcntl.h>
#include <stdbool.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_video_device.h"
#include "esp_video_init.h"
#include "esp_video_ioctl.h"
#include "linux/videodev2.h"
#include "settings.h"
#include "webrtc.h"

#define CAM_BUFFERS 2

_Static_assert(VIDEO_BITRATE_KBPS >= 25 && VIDEO_BITRATE_KBPS <= 25000, "VIDEO_BITRATE_KBPS must be 25 to 25000");
_Static_assert(VIDEO_QP_MIN >= 0 && VIDEO_QP_MIN <= VIDEO_QP_MAX && VIDEO_QP_MAX <= 51,
               "VIDEO_QP_MIN and VIDEO_QP_MAX must be 0 to 51, and VIDEO_QP_MIN must not be larger than VIDEO_QP_MAX");
_Static_assert(VIDEO_FPS >= 1 && VIDEO_KEYFRAME_SECONDS >= 1, "VIDEO_FPS and VIDEO_KEYFRAME_SECONDS must be 1 or more");

#define IOCTL_OR_FAIL(fd, cmd, arg, msg) \
    ESP_RETURN_ON_FALSE(ioctl(fd, cmd, arg) == 0, ESP_FAIL, TAG, msg)

static const char *TAG = "video";

static int               s_cam_fd = -1;
static int               s_enc_fd = -1;
static uint8_t          *s_cam_buf[CAM_BUFFERS];  // Raw frames of the camera
static uint8_t          *s_enc_buf;               // H.264 frame of the encoder
static TaskHandle_t      s_task;
static SemaphoreHandle_t s_stopped;
static volatile bool     s_run;

static esp_err_t set_control(int fd, uint32_t ctrl_class, uint32_t id, int32_t value)
{
    struct v4l2_ext_control control = { .id = id, .value = value };
    struct v4l2_ext_controls controls = { .ctrl_class = ctrl_class, .count = 1, .controls = &control };
    return ioctl(fd, VIDIOC_S_EXT_CTRLS, &controls) == 0 ? ESP_OK : ESP_FAIL;
}

static esp_err_t set_format(int fd, uint32_t type, uint32_t pixelformat)
{
    struct v4l2_format format = {
        .type = type,
        .fmt.pix = { .width = VIDEO_WIDTH, .height = VIDEO_HEIGHT, .pixelformat = pixelformat },
    };
    return ioctl(fd, VIDIOC_S_FMT, &format) == 0 ? ESP_OK : ESP_FAIL;
}

static esp_err_t set_frame_rate(int fd, uint32_t type, uint32_t fps)
{
    struct v4l2_streamparm parm = {
        .type = type,
        .parm.capture = { .capability = V4L2_CAP_TIMEPERFRAME, .timeperframe = { .numerator = 1, .denominator = fps } },
    };
    return ioctl(fd, VIDIOC_S_PARM, &parm) == 0 ? ESP_OK : ESP_FAIL;
}

// Allocates `count` driver buffers and maps them into buffers[].
static esp_err_t map_buffers(int fd, uint32_t type, uint8_t **buffers, uint32_t count)
{
    struct v4l2_requestbuffers req = { .count = count, .type = type, .memory = V4L2_MEMORY_MMAP };
    IOCTL_OR_FAIL(fd, VIDIOC_REQBUFS, &req, "Cannot request buffers");
    for (uint32_t i = 0; i < count; i++) {
        struct v4l2_buffer buf = { .type = type, .memory = V4L2_MEMORY_MMAP, .index = i };
        IOCTL_OR_FAIL(fd, VIDIOC_QUERYBUF, &buf, "Cannot query a buffer");
        buffers[i] = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, buf.m.offset);
        ESP_RETURN_ON_FALSE(buffers[i] != MAP_FAILED, ESP_ERR_NO_MEM, TAG, "Cannot map a buffer");
    }
    return ESP_OK;
}

// Selects the sensor mode with the resolution from settings.h.
static esp_err_t select_sensor_mode(uint32_t *sensor_fps)
{
    esp_cam_sensor_format_t mode = { 0 };
    struct v4l2_sensor_format_enum item = { 0 };

    // No change is necessary if the default mode of the sensor is the correct one.
    IOCTL_OR_FAIL(s_cam_fd, VIDIOC_G_SENSOR_FMT, &mode, "Cannot get the sensor mode");
    while (mode.width != VIDEO_WIDTH || mode.height != VIDEO_HEIGHT) {
        if (ioctl(s_cam_fd, VIDIOC_ENUM_SENSOR_FMT, &item) != 0) {
            ESP_LOGE(TAG, "The sensor has no mode %dx%d. Use a resolution from the list above, "
                     "or enable the mode in sdkconfig.defaults", VIDEO_WIDTH, VIDEO_HEIGHT);
            return ESP_ERR_NOT_SUPPORTED;
        }
        mode = item.format;
        item.index++;
        ESP_LOGI(TAG, "Sensor mode: %ux%u, %u fps", mode.width, mode.height, mode.fps);
        if (mode.width == VIDEO_WIDTH && mode.height == VIDEO_HEIGHT) {
            IOCTL_OR_FAIL(s_cam_fd, VIDIOC_S_SENSOR_FMT, &mode, "Cannot set the sensor mode");
        }
    }
    *sensor_fps = mode.fps;
    return ESP_OK;
}

static esp_err_t camera_open(uint32_t *fps)
{
    uint32_t sensor_fps = 0;

    s_cam_fd = open(ESP_VIDEO_MIPI_CSI_DEVICE_NAME, O_RDONLY);
    ESP_RETURN_ON_FALSE(s_cam_fd >= 0, ESP_FAIL, TAG, "Cannot open the camera");
    ESP_RETURN_ON_ERROR(select_sensor_mode(&sensor_fps), TAG, "Cannot select the sensor mode");
    ESP_RETURN_ON_ERROR(set_format(s_cam_fd, V4L2_BUF_TYPE_VIDEO_CAPTURE, V4L2_PIX_FMT_YUV420), TAG,
                        "Cannot set the camera format");

    // The driver can only drop frames, thus the frame rate must divide the sensor frame rate.
    *fps = (uint32_t)VIDEO_FPS < sensor_fps ? (uint32_t)VIDEO_FPS : sensor_fps;
    while (sensor_fps % *fps != 0) {
        (*fps)--;
    }
    if (*fps != (uint32_t)VIDEO_FPS) {
        ESP_LOGW(TAG, "Frame rate %d is not possible with %u fps of the sensor, %u is used", VIDEO_FPS, sensor_fps, *fps);
    }
    ESP_RETURN_ON_ERROR(set_frame_rate(s_cam_fd, V4L2_BUF_TYPE_VIDEO_CAPTURE, *fps), TAG, "Cannot set the frame rate");

    if (VIDEO_FLIP_VERTICAL && set_control(s_cam_fd, V4L2_CTRL_CLASS_USER, V4L2_CID_VFLIP, 1) != ESP_OK) {
        ESP_LOGW(TAG, "The sensor does not support vertical flip");
    }
    if (VIDEO_FLIP_HORIZONTAL && set_control(s_cam_fd, V4L2_CTRL_CLASS_USER, V4L2_CID_HFLIP, 1) != ESP_OK) {
        ESP_LOGW(TAG, "The sensor does not support horizontal flip");
    }

    // A timeout lets video_stop() finish also when the camera gives no frames.
    struct timeval timeout = { .tv_sec = 1 };
    IOCTL_OR_FAIL(s_cam_fd, VIDIOC_S_DQBUF_TIMEOUT, &timeout, "Cannot set the camera timeout");
    return map_buffers(s_cam_fd, V4L2_BUF_TYPE_VIDEO_CAPTURE, s_cam_buf, CAM_BUFFERS);
}

static esp_err_t encoder_open(uint32_t fps)
{
    int gop = fps * VIDEO_KEYFRAME_SECONDS;

    s_enc_fd = open(ESP_VIDEO_H264_DEVICE_NAME, O_RDWR);
    ESP_RETURN_ON_FALSE(s_enc_fd >= 0, ESP_FAIL, TAG, "Cannot open the H.264 encoder");
    ESP_RETURN_ON_ERROR(set_format(s_enc_fd, V4L2_BUF_TYPE_VIDEO_OUTPUT, V4L2_PIX_FMT_YUV420), TAG,
                        "Cannot set the encoder input format");
    ESP_RETURN_ON_ERROR(set_format(s_enc_fd, V4L2_BUF_TYPE_VIDEO_CAPTURE, V4L2_PIX_FMT_H264), TAG,
                        "Cannot set the encoder output format");
    ESP_RETURN_ON_ERROR(set_frame_rate(s_enc_fd, V4L2_BUF_TYPE_VIDEO_OUTPUT, fps), TAG,
                        "Cannot set the encoder frame rate");

    esp_err_t ret = set_control(s_enc_fd, V4L2_CID_CODEC_CLASS, V4L2_CID_MPEG_VIDEO_BITRATE, VIDEO_BITRATE_KBPS * 1000);
    ret |= set_control(s_enc_fd, V4L2_CID_CODEC_CLASS, V4L2_CID_MPEG_VIDEO_H264_I_PERIOD, gop > 120 ? 120 : gop);
    ret |= set_control(s_enc_fd, V4L2_CID_CODEC_CLASS, V4L2_CID_MPEG_VIDEO_H264_MIN_QP, VIDEO_QP_MIN);
    ret |= set_control(s_enc_fd, V4L2_CID_CODEC_CLASS, V4L2_CID_MPEG_VIDEO_H264_MAX_QP, VIDEO_QP_MAX);
    ESP_RETURN_ON_FALSE(ret == ESP_OK, ESP_ERR_INVALID_ARG, TAG, "The encoder rejected a quality setting");

    // The encoder reads the frame directly from the buffer of the camera.
    struct v4l2_requestbuffers req = { .count = 1, .type = V4L2_BUF_TYPE_VIDEO_OUTPUT, .memory = V4L2_MEMORY_USERPTR };
    IOCTL_OR_FAIL(s_enc_fd, VIDIOC_REQBUFS, &req, "Cannot request the encoder input buffer");
    return map_buffers(s_enc_fd, V4L2_BUF_TYPE_VIDEO_CAPTURE, &s_enc_buf, 1);
}

static esp_err_t streams_on(void)
{
    int type;

    for (uint32_t i = 0; i < CAM_BUFFERS; i++) {
        struct v4l2_buffer buf = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP, .index = i };
        IOCTL_OR_FAIL(s_cam_fd, VIDIOC_QBUF, &buf, "Cannot queue a camera buffer");
    }
    struct v4l2_buffer out = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
    IOCTL_OR_FAIL(s_enc_fd, VIDIOC_QBUF, &out, "Cannot queue the encoder buffer");

    type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    IOCTL_OR_FAIL(s_enc_fd, VIDIOC_STREAMON, &type, "Cannot start the encoder output");
    type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    IOCTL_OR_FAIL(s_enc_fd, VIDIOC_STREAMON, &type, "Cannot start the encoder input");
    type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    IOCTL_OR_FAIL(s_cam_fd, VIDIOC_STREAMON, &type, "Cannot start the camera");
    return ESP_OK;
}

static void streams_off(void)
{
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    ioctl(s_cam_fd, VIDIOC_STREAMOFF, &type);
    ioctl(s_enc_fd, VIDIOC_STREAMOFF, &type);
    type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    ioctl(s_enc_fd, VIDIOC_STREAMOFF, &type);
}

// Gets one frame from the camera, encodes it and sends it.
static void process_frame(void)
{
    struct v4l2_buffer cam = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
    if (ioctl(s_cam_fd, VIDIOC_DQBUF, &cam) != 0) {
        ESP_LOGW(TAG, "No frame from the camera");
        return;
    }
    uint32_t pts_ms = esp_timer_get_time() / 1000;

    struct v4l2_buffer in = {
        .type = V4L2_BUF_TYPE_VIDEO_OUTPUT,
        .memory = V4L2_MEMORY_USERPTR,
        .m.userptr = (unsigned long)s_cam_buf[cam.index],
        .length = cam.bytesused,
    };
    struct v4l2_buffer out = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
    if (ioctl(s_enc_fd, VIDIOC_QBUF, &in) == 0 && ioctl(s_enc_fd, VIDIOC_DQBUF, &out) == 0) {
        ioctl(s_enc_fd, VIDIOC_DQBUF, &in);
        if (out.bytesused > 0) {
            webrtc_send_video(s_enc_buf, out.bytesused, pts_ms);
        }
        ioctl(s_enc_fd, VIDIOC_QBUF, &out);
    } else {
        ESP_LOGW(TAG, "Cannot encode a frame");
    }
    ioctl(s_cam_fd, VIDIOC_QBUF, &cam);
}

static void video_task(void *arg)
{
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        // The encoder starts each stream with a key frame.
        if (streams_on() == ESP_OK) {
            while (s_run) {
                process_frame();
            }
        }
        streams_off();
        xSemaphoreGive(s_stopped);
    }
}

void video_start(void)
{
    s_run = true;
    xTaskNotifyGive(s_task);
}

void video_stop(void)
{
    if (s_run) {
        s_run = false;
        xSemaphoreTake(s_stopped, portMAX_DELAY);
    }
}

esp_err_t video_init(i2c_master_bus_handle_t i2c_bus)
{
    uint32_t fps = 0;
    const esp_video_init_csi_config_t csi_config = {
        .sccb_config = { .init_sccb = false, .i2c_handle = i2c_bus, .freq = 100000 },
        .reset_pin = -1,
        .pwdn_pin = -1,
    };
    const esp_video_init_config_t config = { .csi = &csi_config };
    ESP_RETURN_ON_ERROR(esp_video_init(&config), TAG, "Cannot init the camera. Check the camera cable");
    ESP_RETURN_ON_ERROR(camera_open(&fps), TAG, "Camera setup failed");
    ESP_RETURN_ON_ERROR(encoder_open(fps), TAG, "Encoder setup failed");
    ESP_LOGI(TAG, "%dx%d, %u fps, %d kbit/s", VIDEO_WIDTH, VIDEO_HEIGHT, fps, VIDEO_BITRATE_KBPS);

    s_stopped = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(s_stopped && xTaskCreatePinnedToCore(video_task, "video", 8 * 1024, NULL, 10, &s_task, 0) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "Cannot create the video task");
    return ESP_OK;
}
