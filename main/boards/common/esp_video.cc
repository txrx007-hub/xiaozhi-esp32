#include "sdkconfig.h"

#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <unistd.h>
#include <algorithm>
#include <cstdio>
#include <cstring>

#include "esp_imgfx_color_convert.h"
#include "esp_video_device.h"
#include "esp_video_init.h"
#include "linux/videodev2.h"

#include "board.h"
#include "display.h"
#include "freeze_guard.h"
#include "esp_jpeg_common.h"
#include "esp_video.h"
#include "esp_video_ioctl.h"
#include "jpg/image_to_jpeg.h"
#include "jpg/jpeg_to_image.h"

#include <sys/time.h>
#include "lvgl_display.h"
#include "mcp_server.h"
#include "system_info.h"

#ifdef CONFIG_XIAOZHI_ENABLE_CAMERA_DEBUG_MODE
#undef LOG_LOCAL_LEVEL
#define LOG_LOCAL_LEVEL MAX(CONFIG_LOG_DEFAULT_LEVEL, ESP_LOG_DEBUG)
#endif                // CONFIG_XIAOZHI_ENABLE_CAMERA_DEBUG_MODE
#include <esp_log.h>  // should be after LOCAL_LOG_LEVEL definition

#ifdef CONFIG_XIAOZHI_ENABLE_ROTATE_CAMERA_IMAGE
#ifdef CONFIG_IDF_TARGET_ESP32P4
#include "driver/ppa.h"
#if defined(CONFIG_XIAOZHI_CAMERA_IMAGE_ROTATION_ANGLE_90)
#define IMAGE_ROTATION_ANGLE (PPA_SRM_ROTATION_ANGLE_270)
#elif defined(CONFIG_XIAOZHI_CAMERA_IMAGE_ROTATION_ANGLE_270)
#define IMAGE_ROTATION_ANGLE (PPA_SRM_ROTATION_ANGLE_90)
#else
#error "CONFIG_XIAOZHI_CAMERA_IMAGE_ROTATION_ANGLE is not set"
#endif  // angle
#else   // target
#include "esp_imgfx_rotate.h"
#if defined(CONFIG_XIAOZHI_CAMERA_IMAGE_ROTATION_ANGLE_90)
#define IMAGE_ROTATION_ANGLE (90)
#elif defined(CONFIG_XIAOZHI_CAMERA_IMAGE_ROTATION_ANGLE_270)
#define IMAGE_ROTATION_ANGLE (270)
#else
#error "CONFIG_XIAOZHI_CAMERA_IMAGE_ROTATION_ANGLE is not set"
#endif  // angle
#endif  // target
#endif  // CONFIG_XIAOZHI_ENABLE_ROTATE_CAMERA_IMAGE

#define TAG "EspVideo"

namespace {

// WALL-E: idle stop of the sensor stream (see EspVideo::SetIdleOff).
constexpr int64_t kIdleOffUs = 6 * 1000 * 1000;      // stream stops this long after the last picture

// Where the internal RAM goes: the audio path and the Wi-Fi stack live on it, and it is what runs short first.
void LogHeap(const char* where) {
    ESP_LOGI(TAG, "heap %s: internal free %u KB (largest %u KB), PSRAM free %u KB", where,
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024),
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
}

}  // namespace

#if CONFIG_XIAOZHI_CAMERA_MIRROR_CONFIGURED
#if CONFIG_XIAOZHI_CAMERA_HMIRROR
static constexpr bool kConfiguredHMirror = true;
#else
static constexpr bool kConfiguredHMirror = false;
#endif
#if CONFIG_XIAOZHI_CAMERA_VFLIP
static constexpr bool kConfiguredVFlip = true;
#else
static constexpr bool kConfiguredVFlip = false;
#endif
#endif

#if defined(CONFIG_CAMERA_SENSOR_SWAP_PIXEL_BYTE_ORDER) || \
    defined(CONFIG_XIAOZHI_ENABLE_CAMERA_ENDIANNESS_SWAP)
#pragma message( \
    "CAMERA_SENSOR_SWAP_PIXEL_BYTE_ORDER or CONFIG_XIAOZHI_ENABLE_CAMERA_ENDIANNESS_SWAP is enabled; verify YUV422 image integrity")
#endif

#if CONFIG_XIAOZHI_ENABLE_CAMERA_DEBUG_MODE
#define CAM_PRINT_FOURCC(pixelformat)       \
    char fourcc[5];                         \
    fourcc[0] = pixelformat & 0xFF;         \
    fourcc[1] = (pixelformat >> 8) & 0xFF;  \
    fourcc[2] = (pixelformat >> 16) & 0xFF; \
    fourcc[3] = (pixelformat >> 24) & 0xFF; \
    fourcc[4] = '\0';                       \
    ESP_LOGD(TAG, "FOURCC: '%c%c%c%c'", fourcc[0], fourcc[1], fourcc[2], fourcc[3]);

// for compatibility with old esp_video version
#ifndef MAP_FAILED
#define MAP_FAILED nullptr
#endif

__attribute__((weak)) esp_err_t esp_video_deinit(void) { return ESP_ERR_NOT_SUPPORTED; }
// end of for compatibility with old esp_video version

static void log_available_video_devices() {
    for (int i = 0; i < 50; i++) {
        char path[16];
        snprintf(path, sizeof(path), "/dev/video%d", i);
        int fd = open(path, O_RDONLY);
        if (fd >= 0) {
            ESP_LOGD(TAG, "found video device: %s", path);
            close(fd);
        }
    }
}
#else
#define CAM_PRINT_FOURCC(pixelformat) (void)0;
#endif  // CONFIG_XIAOZHI_ENABLE_CAMERA_DEBUG_MODE

EspVideo::EspVideo(const esp_video_init_config_t& config) { Open(config); }

// WALL-E: the constructor's work, also used by Restart() to bring the same camera object up again.
void EspVideo::Open(const esp_video_init_config_t& config) {
    LogHeap("before esp_video_init");
    if (esp_video_init(&config) != ESP_OK) {
        ESP_LOGE(TAG, "esp_video_init failed");
        return;
    }

#ifdef CONFIG_XIAOZHI_ENABLE_CAMERA_DEBUG_MODE
    esp_log_level_set(TAG, ESP_LOG_DEBUG);
#endif  // CONFIG_XIAOZHI_ENABLE_CAMERA_DEBUG_MODE

    const char* video_device_name = nullptr;

    if (false) { /* 用于构建 else if */
    }
#if CONFIG_ESP_VIDEO_ENABLE_MIPI_CSI_VIDEO_DEVICE
    else if (config.csi != nullptr) {
        video_device_name = ESP_VIDEO_MIPI_CSI_DEVICE_NAME;
    }
#endif
#if CONFIG_ESP_VIDEO_ENABLE_DVP_VIDEO_DEVICE
    else if (config.dvp != nullptr) {
        video_device_name = ESP_VIDEO_DVP_DEVICE_NAME;
    }
#endif
#if CONFIG_ESP_VIDEO_ENABLE_HW_JPEG_VIDEO_DEVICE
    else if (config.jpeg != nullptr) {
        video_device_name = ESP_VIDEO_JPEG_DEVICE_NAME;
    }
#endif
#if CONFIG_ESP_VIDEO_ENABLE_SPI_VIDEO_DEVICE
    else if (config.spi != nullptr) {
        video_device_name = ESP_VIDEO_SPI_DEVICE_NAME;
    }
#endif
#if CONFIG_ESP_VIDEO_ENABLE_USB_UVC_VIDEO_DEVICE
    else if (config.usb_uvc != nullptr) {
        video_device_name = ESP_VIDEO_USB_UVC_DEVICE_NAME(0);
    }
#endif

    if (video_device_name == nullptr) {
        ESP_LOGE(TAG, "no video device is enabled");
        return;
    }

    video_fd_ = open(video_device_name, O_RDWR);

    if (video_fd_ < 0) {
        ESP_LOGE(TAG, "open %s failed, errno=%d(%s)", video_device_name, errno, strerror(errno));
#if CONFIG_XIAOZHI_ENABLE_CAMERA_DEBUG_MODE
        log_available_video_devices();
#endif  // CONFIG_XIAOZHI_ENABLE_CAMERA_DEBUG_MODE
        return;
    }

    struct v4l2_capability cap = {};
    if (ioctl(video_fd_, VIDIOC_QUERYCAP, &cap) != 0) {
        ESP_LOGE(TAG, "VIDIOC_QUERYCAP failed, errno=%d(%s)", errno, strerror(errno));
        close(video_fd_);
        video_fd_ = -1;
        return;
    }

    ESP_LOGD(TAG,
             "VIDIOC_QUERYCAP: driver=%s, card=%s, bus_info=%s, version=0x%08lx, "
             "capabilities=0x%08lx, device_caps=0x%08lx",
             cap.driver, cap.card, cap.bus_info, cap.version, cap.capabilities, cap.device_caps);

    struct v4l2_format format = {};
    format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(video_fd_, VIDIOC_G_FMT, &format) != 0) {
        ESP_LOGE(TAG, "VIDIOC_G_FMT failed, errno=%d(%s)", errno, strerror(errno));
        close(video_fd_);
        video_fd_ = -1;
        return;
    }
    ESP_LOGD(TAG, "VIDIOC_G_FMT: pixelformat=0x%08lx, width=%ld, height=%ld",
             format.fmt.pix.pixelformat, format.fmt.pix.width, format.fmt.pix.height);
    CAM_PRINT_FOURCC(format.fmt.pix.pixelformat);

    struct v4l2_format setformat = {};
    setformat.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
#ifdef CONFIG_XIAOZHI_ENABLE_ROTATE_CAMERA_IMAGE
    sensor_width_ = format.fmt.pix.width;
    sensor_height_ = format.fmt.pix.height;
#endif  // CONFIG_XIAOZHI_ENABLE_ROTATE_CAMERA_IMAGE
    setformat.fmt.pix.width = format.fmt.pix.width;
    setformat.fmt.pix.height = format.fmt.pix.height;

    struct v4l2_fmtdesc fmtdesc = {};
    fmtdesc.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmtdesc.index = 0;
    uint32_t best_fmt = 0;
    int best_rank = 1 << 30;  // large number

    // esp_video 2.x uses the packed YUYV/UYVY FOURCC values. Keep YUV422P
    // for compatibility with esp_video 1.x, where it was used for YUYV data.
#if defined(CONFIG_XIAOZHI_ENABLE_ROTATE_CAMERA_IMAGE) && defined(CONFIG_SOC_PPA_SUPPORTED)
    auto get_rank = [](uint32_t fmt) -> int {
        switch (fmt) {
            case V4L2_PIX_FMT_RGB24:
                return 0;
            case V4L2_PIX_FMT_RGB565:
            case V4L2_PIX_FMT_RGB565X:  // byte-swapped to RGB565 in Capture()
                return 1;
#ifdef CONFIG_XIAOZHI_ENABLE_HARDWARE_JPEG_ENCODER
            case V4L2_PIX_FMT_YUV420:  // 软件 JPEG 编码器不支持 YUV420 格式
                return 2;
#endif  // CONFIG_XIAOZHI_ENABLE_HARDWARE_JPEG_ENCODER
            case V4L2_PIX_FMT_YUYV:
            case V4L2_PIX_FMT_UYVY:
                return 3;
            case V4L2_PIX_FMT_GREY:
            case V4L2_PIX_FMT_YUV422P:
            default:
                return 1 << 29;  // unsupported
        }
    };
#else
    auto get_rank = [](uint32_t fmt) -> int {
        switch (fmt) {
            case V4L2_PIX_FMT_YUYV:
            case V4L2_PIX_FMT_UYVY:
            case V4L2_PIX_FMT_YUV422P:
                return 10;
            case V4L2_PIX_FMT_RGB565:
            case V4L2_PIX_FMT_RGB565X:  // byte-swapped to RGB565 in Capture()
                return 11;
            case V4L2_PIX_FMT_RGB24:
                return 12;
#ifdef CONFIG_XIAOZHI_ENABLE_HARDWARE_JPEG_ENCODER
            case V4L2_PIX_FMT_YUV420:
                return 13;
#endif  // CONFIG_XIAOZHI_ENABLE_HARDWARE_JPEG_ENCODER
#ifdef CONFIG_XIAOZHI_CAMERA_ALLOW_JPEG_INPUT
            case V4L2_PIX_FMT_JPEG:
                return 5;
#endif  // CONFIG_XIAOZHI_CAMERA_ALLOW_JPEG_INPUT
            case V4L2_PIX_FMT_GREY:
                return 20;
            default:
                return 1 << 29;  // unsupported
        }
    };
#endif
    while (ioctl(video_fd_, VIDIOC_ENUM_FMT, &fmtdesc) == 0) {
        ESP_LOGD(TAG, "VIDIOC_ENUM_FMT: pixelformat=0x%08lx, description=%s", fmtdesc.pixelformat,
                 fmtdesc.description);
        CAM_PRINT_FOURCC(fmtdesc.pixelformat);
        int rank = get_rank(fmtdesc.pixelformat);
        if (rank < best_rank) {
            best_rank = rank;
            best_fmt = fmtdesc.pixelformat;
        }
        fmtdesc.index++;
    }
    if (best_rank < (1 << 29)) {
        setformat.fmt.pix.pixelformat = best_fmt;
        sensor_format_ = best_fmt;
    }

    if (!setformat.fmt.pix.pixelformat) {
        ESP_LOGE(TAG, "no supported pixel format found");
        close(video_fd_);
        video_fd_ = -1;
        sensor_format_ = 0;
        return;
    }

    ESP_LOGD(TAG, "selected pixel format: 0x%08lx", setformat.fmt.pix.pixelformat);

    if (ioctl(video_fd_, VIDIOC_S_FMT, &setformat) != 0) {
        ESP_LOGE(TAG, "VIDIOC_S_FMT failed, errno=%d(%s)", errno, strerror(errno));
        close(video_fd_);
        video_fd_ = -1;
        sensor_format_ = 0;
        return;
    }

#if CONFIG_XIAOZHI_CAMERA_MIRROR_CONFIGURED
    SetHMirror(kConfiguredHMirror);
    SetVFlip(kConfiguredVFlip);
#endif

#ifdef CONFIG_XIAOZHI_ENABLE_ROTATE_CAMERA_IMAGE
    frame_.width = setformat.fmt.pix.height;
    frame_.height = setformat.fmt.pix.width;
#else
    frame_.width = setformat.fmt.pix.width;
    frame_.height = setformat.fmt.pix.height;
#endif

    // 申请缓冲并mmap
    struct v4l2_requestbuffers req = {};
    req.count = strcmp(video_device_name, ESP_VIDEO_MIPI_CSI_DEVICE_NAME) == 0 ? 2 : 1;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (ioctl(video_fd_, VIDIOC_REQBUFS, &req) != 0) {
        ESP_LOGE(TAG, "VIDIOC_REQBUFS failed");
        close(video_fd_);
        video_fd_ = -1;
        sensor_format_ = 0;
        return;
    }
    mmap_buffers_.resize(req.count);
    for (uint32_t i = 0; i < req.count; i++) {
        struct v4l2_buffer buf = {};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (ioctl(video_fd_, VIDIOC_QUERYBUF, &buf) != 0) {
            ESP_LOGE(TAG, "VIDIOC_QUERYBUF failed");
            close(video_fd_);
            video_fd_ = -1;
            sensor_format_ = 0;
            return;
        }
        void* start =
            mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, video_fd_, buf.m.offset);
        if (start == MAP_FAILED) {
            ESP_LOGE(TAG, "mmap failed");
            close(video_fd_);
            video_fd_ = -1;
            sensor_format_ = 0;
            return;
        }
        mmap_buffers_[i].start = start;
        mmap_buffers_[i].length = buf.length;

        if (ioctl(video_fd_, VIDIOC_QBUF, &buf) != 0) {
            ESP_LOGE(TAG, "VIDIOC_QBUF failed");
            close(video_fd_);
            video_fd_ = -1;
            sensor_format_ = 0;
            return;
        }
    }

    LogHeap("buffers ready, stream still off");
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(video_fd_, VIDIOC_STREAMON, &type) != 0) {
        ESP_LOGE(TAG, "VIDIOC_STREAMON failed");
        close(video_fd_);
        video_fd_ = -1;
        sensor_format_ = 0;
        return;
    }
    stream_since_us_ = esp_timer_get_time();
    last_use_us_ = stream_since_us_;
    stream_running_ = true;
    ++stream_starts_;
    LogHeap("stream on");

    // WALL-E: esp_video's own default is portMAX_DELAY - no timeout at all - so if the sensor
    // ever stops producing frames (a stuck DVP bus, a brownout under motor load, ...) VIDIOC_DQBUF
    // in Capture() blocks its caller forever instead of failing. A real "take a photo" request
    // hung exactly this way, freezing the screen on whatever cue was showing at the time. Bound it.
    struct timeval dqbuf_timeout = {.tv_sec = 3, .tv_usec = 0};
    if (ioctl(video_fd_, VIDIOC_S_DQBUF_TIMEOUT, &dqbuf_timeout) != 0) {
        ESP_LOGW(TAG, "VIDIOC_S_DQBUF_TIMEOUT failed; camera capture has no timeout");
    }

#ifdef CONFIG_ESP_VIDEO_ENABLE_ISP_VIDEO_DEVICE
    // 当启用 ISP 时，ISP 需要一些照片来初始化参数，因此开启后后台拍摄5s照片并丢弃
    xTaskCreate(
        [](void* arg) {
            EspVideo* self = static_cast<EspVideo*>(arg);
            uint16_t capture_count = 0;
            TickType_t start = xTaskGetTickCount();
            TickType_t duration = 5000 / portTICK_PERIOD_MS;  // 5s
            while ((xTaskGetTickCount() - start) < duration) {
                struct v4l2_buffer buf = {};
                buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
                buf.memory = V4L2_MEMORY_MMAP;
                if (ioctl(self->video_fd_, VIDIOC_DQBUF, &buf) != 0) {
                    ESP_LOGE(TAG, "VIDIOC_DQBUF failed during init");
                    vTaskDelay(10 / portTICK_PERIOD_MS);
                    continue;
                }
                if (ioctl(self->video_fd_, VIDIOC_QBUF, &buf) != 0) {
                    ESP_LOGE(TAG, "VIDIOC_QBUF failed during init");
                }
                capture_count++;
            }
            ESP_LOGI(TAG, "Camera init success, captured %d frames in %lums", capture_count,
                     (unsigned long)((xTaskGetTickCount() - start) * portTICK_PERIOD_MS));
            self->streaming_on_ = true;
            vTaskDelete(NULL);
        },
        "CameraInitTask", 4096, this, 5, nullptr);
#else
    ESP_LOGI(TAG, "Camera init success");
    streaming_on_ = true;
#endif  // CONFIG_ESP_VIDEO_ENABLE_ISP_VIDEO_DEVICE
}

EspVideo::~EspVideo() {
    if (idle_timer_ != nullptr) {
        esp_timer_stop(static_cast<esp_timer_handle_t>(idle_timer_));
        esp_timer_delete(static_cast<esp_timer_handle_t>(idle_timer_));
        idle_timer_ = nullptr;
    }
    Close();
}

bool EspVideo::StreamStartLocked() {
    if (stream_running_) {
        return true;
    }
    if (video_fd_ < 0 || !streaming_on_) {
        return false;
    }
    const int64_t t0 = esp_timer_get_time();
    // STREAMOFF emptied the queue and reset the buffers: hand them back before the stream starts again.
    for (size_t i = 0; i < mmap_buffers_.size(); ++i) {
        struct v4l2_buffer buf = {};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (ioctl(video_fd_, VIDIOC_QBUF, &buf) != 0) {
            ESP_LOGW(TAG, "stream start: VIDIOC_QBUF %u failed, errno=%d", (unsigned)i, errno);
        }
    }
    LogHeap("before stream start");
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(video_fd_, VIDIOC_STREAMON, &type) != 0) {
        ESP_LOGE(TAG, "stream start: VIDIOC_STREAMON failed, errno=%d", errno);
        return false;
    }
    stream_since_us_ = esp_timer_get_time();
    last_use_us_ = stream_since_us_;
    stream_running_ = true;
    ++stream_starts_;
    OnStreamOn();
    // The sensor wakes from software power-down and its exposure settles: throw away the frames of the first second (at least one must arrive).
    uint32_t frames = 0;
    const int64_t warmup_us = static_cast<int64_t>(WarmupMs()) * 1000;
    while (frames == 0 || esp_timer_get_time() - t0 < warmup_us) {
        struct v4l2_buffer buf = {};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        if (ioctl(video_fd_, VIDIOC_DQBUF, &buf) != 0) {
            break;   // the DQBUF timeout (3 s) ran out: no frames
        }
        if (ioctl(video_fd_, VIDIOC_QBUF, &buf) != 0) {
            ESP_LOGE(TAG, "stream start: VIDIOC_QBUF failed");
            break;
        }
        ++frames;
    }
    last_warmup_frames_ = frames;
    ESP_LOGI(TAG, "stream started: %u warm-up frame(s) in %d ms (start #%u)", (unsigned)frames,
             static_cast<int>((esp_timer_get_time() - t0) / 1000), (unsigned)stream_starts_.load());
    LogHeap("stream started");
    if (frames == 0) {
        ESP_LOGE(TAG, "stream started but no frame arrived; stopping it again");
        StreamStopLocked();
        return false;
    }
    OnStreamStarted();
    return true;
}

void EspVideo::StreamStopLocked() {
    if (!stream_running_ || video_fd_ < 0) {
        return;
    }
    LogHeap("before stream stop");
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(video_fd_, VIDIOC_STREAMOFF, &type) != 0) {
        ESP_LOGE(TAG, "stream stop: VIDIOC_STREAMOFF failed, errno=%d", errno);
        return;
    }
    stream_on_total_us_ += esp_timer_get_time() - stream_since_us_;
    stream_running_ = false;
    ++stream_stops_;
    ESP_LOGI(TAG, "stream stopped while idle (stop #%u, on for %u s in total)", (unsigned)stream_stops_.load(), (unsigned)(stream_on_total_us_ / 1000000));
    LogHeap("stream stopped");
}

void EspVideo::IdleTick(void* arg) {
    auto* self = static_cast<EspVideo*>(arg);
    if (!self->idle_off_ || !self->stream_running_ || esp_timer_get_time() - self->last_use_us_ < kIdleOffUs) {
        return;
    }
    if (!self->capture_mutex_.try_lock()) {
        return;   // a picture is being taken; the next tick looks again
    }
    std::lock_guard<std::mutex> lock(self->capture_mutex_, std::adopt_lock);
    if (self->stream_running_ && esp_timer_get_time() - self->last_use_us_ >= kIdleOffUs) {
        self->StreamStopLocked();
    }
}

void EspVideo::SetIdleOff(bool on) {
    if (on == idle_off_) {
        return;
    }
    idle_off_ = on;
    if (on) {
        last_use_us_ = esp_timer_get_time();
        if (idle_timer_ == nullptr) {
            esp_timer_create_args_t args = {};
            args.callback = &EspVideo::IdleTick;
            args.arg = this;
            args.dispatch_method = ESP_TIMER_TASK;
            args.name = "cam_idle";
            esp_timer_handle_t handle = nullptr;
            if (esp_timer_create(&args, &handle) != ESP_OK) {
                ESP_LOGE(TAG, "idle stop: no timer");
                idle_off_ = false;
                return;
            }
            idle_timer_ = handle;
        }
        esp_timer_start_periodic(static_cast<esp_timer_handle_t>(idle_timer_), 1000 * 1000);
        ESP_LOGI(TAG, "idle stop on: the stream stops %d s after the last picture", static_cast<int>(kIdleOffUs / 1000000));
    } else {
        if (idle_timer_ != nullptr) {
            esp_timer_stop(static_cast<esp_timer_handle_t>(idle_timer_));
        }
        ESP_LOGI(TAG, "idle stop off: the stream runs all the time");
        WakeStream();
    }
}

bool EspVideo::WakeStream() {
    std::lock_guard<std::mutex> lock(capture_mutex_);
    last_use_us_ = esp_timer_get_time();
    return StreamStartLocked();
}

const char* EspVideo::StreamState() const {
    if (video_fd_ < 0) {
        return "none";
    }
    return stream_running_ ? "on" : "off";
}

uint32_t EspVideo::StreamOnSeconds() const {
    uint64_t total = stream_on_total_us_;
    if (stream_running_) {
        total += esp_timer_get_time() - stream_since_us_;
    }
    return static_cast<uint32_t>(total / 1000000);
}

// WALL-E: the destructor's work, also used by Restart(): stream off, buffers unmapped, device closed, esp_video torn down.
void EspVideo::Close() {
    if (stream_running_ && video_fd_ >= 0) {
        int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        ioctl(video_fd_, VIDIOC_STREAMOFF, &type);
        stream_on_total_us_ += esp_timer_get_time() - stream_since_us_;
        ++stream_stops_;
    }
    stream_running_ = false;
    streaming_on_ = false;
    for (auto& b : mmap_buffers_) {
        if (b.start && b.length) {
            munmap(b.start, b.length);
        }
    }
    mmap_buffers_.clear();
    if (video_fd_ >= 0) {
        close(video_fd_);
        video_fd_ = -1;
    }
    sensor_format_ = 0;
    esp_video_deinit();
}

bool EspVideo::Restart(const esp_video_init_config_t& config, int pause_ms) {
    std::lock_guard<std::mutex> lock(capture_mutex_);
    Close();
    vTaskDelay(pdMS_TO_TICKS(pause_ms));   // sensor without its clock for a moment: a clean start, like a power cycle as far as software can do one
    Open(config);
    return video_fd_ >= 0 && streaming_on_;
}

void EspVideo::SetExplainUrl(const std::string& url, const std::string& token) {
    explain_url_ = url;
    explain_token_ = token;
}

std::string EspVideo::DetectSensorName() {
    std::lock_guard<std::mutex> lock(capture_mutex_);
    if (video_fd_ < 0) {
        return "";
    }
    esp_cam_sensor_id_t id = {};
    struct v4l2_ext_control ctrl = {};
    ctrl.id = ESP_CAM_SENSOR_IOC_G_CHIP_ID;
    ctrl.size = sizeof(id);
    ctrl.p_u8 = reinterpret_cast<uint8_t*>(&id);
    struct v4l2_ext_controls ctrls = {};
    ctrls.ctrl_class = V4L2_CTRL_CLASS_ESP_CAM_IOCTL;
    ctrls.count = 1;
    ctrls.controls = &ctrl;
    if (ioctl(video_fd_, VIDIOC_G_EXT_CTRLS, &ctrls) != 0) {
        return "unknown";
    }
    switch (id.pid) {
        case 0x3660: return "OV3660";
        case 0x5640: return "OV5640";
        case 0x26:   return "OV2640";  // the OV2640 reports a one-byte PID of 0x26
        default: {
            char buf[32];
            snprintf(buf, sizeof(buf), "unknown (PID 0x%04x)", id.pid);
            return buf;
        }
    }
}

bool EspVideo::WriteSensorReg(uint16_t reg, uint8_t value) {
    std::lock_guard<std::mutex> lock(capture_mutex_);
    return WriteSensorRegLocked(reg, value);
}

// The caller holds capture_mutex_.
bool EspVideo::WriteSensorRegLocked(uint16_t reg, uint8_t value) {
    if (video_fd_ < 0) {
        return false;
    }
    last_use_us_ = esp_timer_get_time();   // sensor set-up work (focus program, settings) keeps the stream from being stopped under it
    esp_cam_sensor_reg_val_t reg_val = {};
    reg_val.regaddr = reg;
    reg_val.value = value;
    struct v4l2_ext_control ctrl = {};
    ctrl.id = ESP_CAM_SENSOR_IOC_S_REG;
    ctrl.size = sizeof(reg_val);
    ctrl.p_u8 = reinterpret_cast<uint8_t*>(&reg_val);
    struct v4l2_ext_controls ctrls = {};
    ctrls.ctrl_class = V4L2_CTRL_CLASS_ESP_CAM_IOCTL;
    ctrls.count = 1;
    ctrls.controls = &ctrl;
    return ioctl(video_fd_, VIDIOC_S_EXT_CTRLS, &ctrls) == 0;
}

bool EspVideo::ReadSensorReg(uint16_t reg, uint8_t* value) {
    std::lock_guard<std::mutex> lock(capture_mutex_);
    if (video_fd_ < 0 || value == nullptr) {
        return false;
    }
    last_use_us_ = esp_timer_get_time();
    esp_cam_sensor_reg_val_t reg_val = {};
    reg_val.regaddr = reg;
    struct v4l2_ext_control ctrl = {};
    ctrl.id = ESP_CAM_SENSOR_IOC_G_REG;
    ctrl.size = sizeof(reg_val);
    ctrl.p_u8 = reinterpret_cast<uint8_t*>(&reg_val);
    struct v4l2_ext_controls ctrls = {};
    ctrls.ctrl_class = V4L2_CTRL_CLASS_ESP_CAM_IOCTL;
    ctrls.count = 1;
    ctrls.controls = &ctrl;
    if (ioctl(video_fd_, VIDIOC_G_EXT_CTRLS, &ctrls) != 0) {
        return false;
    }
    *value = static_cast<uint8_t>(reg_val.value);
    return true;
}

bool EspVideo::ProbeFrame() {
    std::lock_guard<std::mutex> lock(capture_mutex_);
    if (!streaming_on_ || video_fd_ < 0) {
        return false;
    }
    last_use_us_ = esp_timer_get_time();
    if (!stream_running_) {
        return StreamStartLocked();   // it only returns true after a frame arrived: that is the proof
    }
    struct v4l2_buffer buf = {};
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buf.memory = V4L2_MEMORY_MMAP;
    if (ioctl(video_fd_, VIDIOC_DQBUF, &buf) != 0) {
        return false;
    }
    if (ioctl(video_fd_, VIDIOC_QBUF, &buf) != 0) {
        ESP_LOGE(TAG, "ProbeFrame: VIDIOC_QBUF failed");
        return false;
    }
    return true;
}

// A picture that did not come out is tried once more after a short pause: the first failure is usually a short memory squeeze (the PSRAM is
// fragmented after hours of running) or a damaged frame. CaptureError() says what went wrong; the log has the memory figures.
bool EspVideo::CaptureJpeg(uint8_t quality, uint8_t** out, size_t* out_len, int frames, bool preview) {
    for (int attempt = 1; attempt <= 2; ++attempt) {
        if (attempt > 1) {
            vTaskDelay(pdMS_TO_TICKS(300));
        }
        if (CaptureJpegOnce(quality, out, out_len, frames, preview)) {
            ++jpegs_made_;
            return true;
        }
        ESP_LOGW(TAG, "CaptureJpeg attempt %d failed: %s (PSRAM free %u KB, largest block %u KB, internal largest %u KB)", attempt, capture_error_,
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024));
    }
    ++jpegs_failed_;
    return false;
}

bool EspVideo::CaptureJpegOnce(uint8_t quality, uint8_t** out, size_t* out_len, int frames, bool preview) {
    *out = nullptr;
    *out_len = 0;
    capture_error_ = "no frame from the camera";
    if (!CaptureImpl(frames, preview)) {  // the base class: no shutter sound; the screen shows the picture for 2 s like for any photo (not in fast mode)
        return false;
    }
    // The frame is encoded where it lies, under the lock (another capture would replace it the moment the lock is free): a private copy would
    // need a second 600 KB block of PSRAM, the very thing that runs short first after hours of running.
    std::lock_guard<std::mutex> lock(capture_mutex_);
    if (frame_.data == nullptr || frame_.len == 0) {
        capture_error_ = "the frame was empty";
        return false;
    }
    // The encoder needs more stack than the web server's task has: run it in a thread, as Explain() does.
    bool ok = false;
    std::thread encoder([&]() {
        ok = image_to_jpeg(frame_.data, frame_.len, frame_.width ? frame_.width : 320, frame_.height ? frame_.height : 240, frame_.format, quality, out, out_len);
    });
    encoder.join();
    ReleaseFrame();  // the JPEG is all that is needed from here on
    if (!ok || *out == nullptr || *out_len == 0) {
        if (*out != nullptr) {
            heap_caps_free(*out);
        }
        *out = nullptr;
        *out_len = 0;
        capture_error_ = "the picture could not be turned into a JPEG (memory)";
        return false;
    }
    capture_error_ = "";
    return true;
}

void EspVideo::ReleaseFrame() {
    if (frame_.data != nullptr) {
        heap_caps_free(frame_.data);
        frame_.data = nullptr;
    }
    frame_.len = 0;
}

bool EspVideo::Capture() { return CaptureImpl(3, true); }

// frames: the number of frames taken, the last one is used. The queue holds older frames (filled while nobody asked): right after the camera has moved the
// first one is from before or during the move (blurred, or the old view), so a look after a turn takes all three. Between turns of the follow mode one is enough.
// preview = false: nothing is made for the screen (saves the colour conversion of the preview, which nobody sees in a look).
bool EspVideo::CaptureImpl(int frames, bool preview) {
    // WALL-E: a stream stopped while idle is woken before the capture lock is taken, so the sensor's own set-up (the focus) can use the lock
    // while the picture waits for it.
    if (!stream_running_ && streaming_on_ && video_fd_ >= 0 && WakeStream()) {
        WaitSensorSettled();
    }
    std::lock_guard<std::mutex> lock(capture_mutex_);
    if (encoder_thread_.joinable()) {
        encoder_thread_.join();
    }

    if (!streaming_on_ || video_fd_ < 0) {
        ESP_LOGE(TAG, "Capture failed: camera did not initialize (streaming_on_=%d, video_fd_=%d)",
                 streaming_on_, video_fd_);
        return false;
    }

    // WALL-E: a picture wakes a stream that was stopped while idle; after the warm-up the next frame is a fresh one, so one is enough.
    bool cold = false;
    if (!stream_running_) {
        if (!StreamStartLocked()) {
            return false;
        }
        cold = true;
    }
    struct UseStamp {   // the idle countdown starts when the picture is done, however it ends
        std::atomic<int64_t>* t;
        ~UseStamp() { *t = esp_timer_get_time(); }
    } use_stamp{&last_use_us_};

    const int take = cold ? 1 : std::clamp(frames, 1, 3);
    // WALL-E: which task takes pictures, and how much PSRAM is free before each (the frame copy below lives until its JPEG has been made).
    ESP_LOGI(TAG, "Capture by task '%s': %d frame(s), preview %d, PSRAM free %u KB", pcTaskGetName(nullptr), take, preview ? 1 : 0,
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    for (int i = 0; i < take; i++) {
        struct v4l2_buffer buf = {};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        if (ioctl(video_fd_, VIDIOC_DQBUF, &buf) != 0) {
            ESP_LOGE(TAG, "VIDIOC_DQBUF failed");
            return false;
        }
        ++frames_taken_;
        if (i == take - 1) {
            // 保存帧副本到PSRAM
            if (frame_.data) {
                heap_caps_free(frame_.data);
                frame_.data = nullptr;
                frame_.format = 0;
            }
            frame_.len = buf.bytesused;
            // WALL-E (rev 142): 16 byte aligned so that the JPEG encoder can read a YUYV frame where it lies (image_to_jpeg.cpp) instead of copying it into a second block
            frame_.data =
                (uint8_t*)heap_caps_aligned_alloc(16, frame_.len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!frame_.data) {
                ESP_LOGE(TAG, "alloc frame copy failed: need allocate %lu bytes", buf.bytesused);
                if (ioctl(video_fd_, VIDIOC_QBUF, &buf) != 0) {
                    ESP_LOGE(TAG, "Cleanup: VIDIOC_QBUF failed");
                }
                return false;
            }

#ifdef CONFIG_XIAOZHI_ENABLE_ROTATE_CAMERA_IMAGE
            ESP_LOGW(TAG,
                     "mmap_buffers_[buf.index].length = %d, sensor_width = %d, sensor_height = %d",
                     mmap_buffers_[buf.index].length, sensor_width_, sensor_height_);
#else
            ESP_LOGW(TAG,
                     "mmap_buffers_[buf.index].length = %d, frame.width = %d, frame.height = %d",
                     mmap_buffers_[buf.index].length, frame_.width, frame_.height);
#endif  // CONFIG_XIAOZHI_ENABLE_ROTATE_CAMERA_IMAGE
            ESP_LOG_BUFFER_HEXDUMP(TAG, mmap_buffers_[buf.index].start,
                                   MIN(mmap_buffers_[buf.index].length, 256), ESP_LOG_DEBUG);

            switch (sensor_format_) {
                case V4L2_PIX_FMT_RGB565:
                case V4L2_PIX_FMT_RGB24:
                case V4L2_PIX_FMT_YUYV:
                case V4L2_PIX_FMT_UYVY:
                case V4L2_PIX_FMT_YUV420:
                case V4L2_PIX_FMT_GREY:
#ifdef CONFIG_XIAOZHI_CAMERA_ALLOW_JPEG_INPUT
                case V4L2_PIX_FMT_JPEG:
#endif  // CONFIG_XIAOZHI_CAMERA_ALLOW_JPEG_INPUT
#ifdef CONFIG_XIAOZHI_ENABLE_CAMERA_ENDIANNESS_SWAP
                {
                    auto src16 = (uint16_t*)mmap_buffers_[buf.index].start;
                    auto dst16 = (uint16_t*)frame_.data;
                    size_t count = (size_t)mmap_buffers_[buf.index].length / 2;
                    for (size_t i = 0; i < count; i++) {
                        dst16[i] = __builtin_bswap16(src16[i]);
                    }
                }
#else
                    memcpy(frame_.data, mmap_buffers_[buf.index].start,
                           MIN(mmap_buffers_[buf.index].length, frame_.len));
#endif  // CONFIG_XIAOZHI_ENABLE_CAMERA_ENDIANNESS_SWAP
                    frame_.format = sensor_format_;
                    break;
                case V4L2_PIX_FMT_YUV422P: {
                    // 这个格式是 422 YUYV，不是 planer
                    frame_.format = V4L2_PIX_FMT_YUYV;
#ifdef CONFIG_XIAOZHI_ENABLE_CAMERA_ENDIANNESS_SWAP
                    {
                        auto src16 = (uint16_t*)mmap_buffers_[buf.index].start;
                        auto dst16 = (uint16_t*)frame_.data;
                        size_t count = (size_t)mmap_buffers_[buf.index].length / 2;
                        for (size_t i = 0; i < count; i++) {
                            dst16[i] = __builtin_bswap16(src16[i]);
                        }
                    }
#else
                    memcpy(frame_.data, mmap_buffers_[buf.index].start,
                           MIN(mmap_buffers_[buf.index].length, frame_.len));
#endif  // CONFIG_XIAOZHI_ENABLE_CAMERA_ENDIANNESS_SWAP
                    break;
                }
                case V4L2_PIX_FMT_RGB565X: {
                    // 大端序的 RGB565 需要转换为小端序
                    // 目前 esp_video 的大小端都会返回格式为 RGB565，不会返回格式为 RGB565X，此 case
                    // 用于未来版本兼容
                    auto src16 = (uint16_t*)mmap_buffers_[buf.index].start;
                    auto dst16 = (uint16_t*)frame_.data;
                    size_t pixel_count = (size_t)frame_.width * (size_t)frame_.height;
                    for (size_t i = 0; i < pixel_count; i++) {
                        dst16[i] = __builtin_bswap16(src16[i]);
                    }
                    frame_.format = V4L2_PIX_FMT_RGB565;
                    break;
                }
                default:
                    ESP_LOGE(TAG, "unsupported sensor format: 0x%08lx", sensor_format_);
                    if (ioctl(video_fd_, VIDIOC_QBUF, &buf) != 0) {
                        ESP_LOGE(TAG, "Cleanup: VIDIOC_QBUF failed");
                    }
                    return false;
            }

#ifdef CONFIG_XIAOZHI_ENABLE_ROTATE_CAMERA_IMAGE
#ifndef CONFIG_SOC_PPA_SUPPORTED
            uint8_t* rotate_dst = (uint8_t*)heap_caps_aligned_alloc(
                64, frame_.len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (rotate_dst == nullptr) {
                ESP_LOGE(TAG, "Failed to allocate memory for rotate image");
                if (ioctl(video_fd_, VIDIOC_QBUF, &buf) != 0) {
                    ESP_LOGE(TAG, "Cleanup: VIDIOC_QBUF failed");
                }
                return false;
            }
            uint8_t* rotate_src = (uint8_t*)frame_.data;

            esp_imgfx_rotate_cfg_t rotate_cfg = {
                .in_res =
                    {
                        .width = static_cast<int16_t>(sensor_width_),
                        .height = static_cast<int16_t>(sensor_height_),
                    },
                .degree = IMAGE_ROTATION_ANGLE,
            };
            switch (frame_.format) {
                case V4L2_PIX_FMT_RGB565:
                    rotate_cfg.in_pixel_fmt = ESP_IMGFX_PIXEL_FMT_RGB565_LE;
                    break;
                case V4L2_PIX_FMT_YUYV:
                case V4L2_PIX_FMT_UYVY:
                    // Rotate packed YUV422 as opaque 16-bit pixels. The rotation
                    // operation only needs the pixel size and does not convert color.
                    rotate_cfg.in_pixel_fmt = ESP_IMGFX_PIXEL_FMT_RGB565_LE;
                    break;
                case V4L2_PIX_FMT_GREY:
                    rotate_cfg.in_pixel_fmt = ESP_IMGFX_PIXEL_FMT_Y;
                    break;
                case V4L2_PIX_FMT_RGB24:
                    rotate_cfg.in_pixel_fmt = ESP_IMGFX_PIXEL_FMT_RGB888;
                    break;
                default:
                    ESP_LOGE(TAG, "unsupported sensor format: 0x%08lx", sensor_format_);
                    if (ioctl(video_fd_, VIDIOC_QBUF, &buf) != 0) {
                        ESP_LOGE(TAG, "Cleanup: VIDIOC_QBUF failed");
                    }
                    return false;
            }
            esp_imgfx_rotate_handle_t rotate_handle = nullptr;
            esp_imgfx_err_t imgfx_err = esp_imgfx_rotate_open(&rotate_cfg, &rotate_handle);
            if (imgfx_err != ESP_IMGFX_ERR_OK || rotate_handle == nullptr) {
                ESP_LOGE(TAG, "esp_imgfx_rotate_create failed");
                if (ioctl(video_fd_, VIDIOC_QBUF, &buf) != 0) {
                    ESP_LOGE(TAG, "Cleanup: VIDIOC_QBUF failed");
                }
                return false;
            }

            esp_imgfx_data_t rotate_input_data = {
                .data = rotate_src,
                .data_len = frame_.len,
            };
            esp_imgfx_data_t rotate_output_data = {
                .data = rotate_dst,
                .data_len = frame_.len,
            };

            imgfx_err =
                esp_imgfx_rotate_process(rotate_handle, &rotate_input_data, &rotate_output_data);
            if (imgfx_err != ESP_IMGFX_ERR_OK) {
                ESP_LOGE(TAG, "esp_imgfx_rotate_process failed");
                heap_caps_free(rotate_dst);
                rotate_dst = nullptr;
                if (ioctl(video_fd_, VIDIOC_QBUF, &buf) != 0) {
                    ESP_LOGE(TAG, "Cleanup: VIDIOC_QBUF failed");
                }
                esp_imgfx_rotate_close(rotate_handle);
                rotate_handle = nullptr;
                return false;
            }

            frame_.data = rotate_dst;

            heap_caps_free(rotate_src);
            rotate_src = nullptr;

            esp_imgfx_rotate_close(rotate_handle);
            rotate_handle = nullptr;
#else   // CONFIG_SOC_PPA_SUPPORTED
            uint8_t* rotate_src = nullptr;

            ppa_srm_color_mode_t ppa_color_mode;
            switch (frame_.format) {
                case V4L2_PIX_FMT_RGB565:
                    rotate_src = (uint8_t*)frame_.data;
                    ppa_color_mode = PPA_SRM_COLOR_MODE_RGB565;
                    break;
                case V4L2_PIX_FMT_RGB24:
                    rotate_src = (uint8_t*)frame_.data;
                    ppa_color_mode = PPA_SRM_COLOR_MODE_RGB888;
                    break;
                case V4L2_PIX_FMT_YUYV:
                case V4L2_PIX_FMT_UYVY: {
                    ESP_LOGW(TAG,
                             "YUV422 format is not supported for PPA rotation, using software "
                             "conversion to RGB888");
                    rotate_src = (uint8_t*)heap_caps_malloc(frame_.width * frame_.height * 3,
                                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                    if (rotate_src == nullptr) {
                        ESP_LOGE(TAG, "Failed to allocate memory for rotate image");
                        if (ioctl(video_fd_, VIDIOC_QBUF, &buf) != 0) {
                            ESP_LOGE(TAG, "Cleanup: VIDIOC_QBUF failed");
                        }
                        return false;
                    }
                    esp_imgfx_color_convert_cfg_t convert_cfg = {
                        .in_res = {.width = static_cast<int16_t>(frame_.width),
                                   .height = static_cast<int16_t>(frame_.height)},
                        .in_pixel_fmt = static_cast<esp_imgfx_pixel_fmt_t>(frame_.format),
                        .out_pixel_fmt = ESP_IMGFX_PIXEL_FMT_RGB888,
                    };
                    esp_imgfx_color_convert_handle_t convert_handle = nullptr;
                    esp_imgfx_err_t err =
                        esp_imgfx_color_convert_open(&convert_cfg, &convert_handle);
                    if (err != ESP_IMGFX_ERR_OK || convert_handle == nullptr) {
                        ESP_LOGE(TAG, "esp_imgfx_color_convert_open failed");
                        heap_caps_free(rotate_src);
                        rotate_src = nullptr;
                        if (ioctl(video_fd_, VIDIOC_QBUF, &buf) != 0) {
                            ESP_LOGE(TAG, "Cleanup: VIDIOC_QBUF failed");
                        }
                        return false;
                    }
                    esp_imgfx_data_t convert_input_data = {
                        .data = frame_.data,
                        .data_len = frame_.len,
                    };
                    esp_imgfx_data_t convert_output_data = {
                        .data = rotate_src,
                        .data_len = static_cast<uint32_t>(frame_.width * frame_.height * 3),
                    };
                    err = esp_imgfx_color_convert_process(convert_handle, &convert_input_data,
                                                          &convert_output_data);
                    if (err != ESP_IMGFX_ERR_OK) {
                        ESP_LOGE(TAG, "esp_imgfx_color_convert_process failed");
                        heap_caps_free(rotate_src);
                        rotate_src = nullptr;
                        esp_imgfx_color_convert_close(convert_handle);
                        convert_handle = nullptr;
                        if (ioctl(video_fd_, VIDIOC_QBUF, &buf) != 0) {
                            ESP_LOGE(TAG, "Cleanup: VIDIOC_QBUF failed");
                        }
                        return false;
                    }
                    esp_imgfx_color_convert_close(convert_handle);
                    convert_handle = nullptr;
                    ppa_color_mode = PPA_SRM_COLOR_MODE_RGB888;
                    heap_caps_free(frame_.data);
                    frame_.data = rotate_src;
                    frame_.len = frame_.width * frame_.height * 3;
                    break;
                }
                default:
                    ESP_LOGE(TAG, "unsupported sensor format for PPA rotation: 0x%08lx",
                             sensor_format_);
                    if (ioctl(video_fd_, VIDIOC_QBUF, &buf) != 0) {
                        ESP_LOGE(TAG, "Cleanup: VIDIOC_QBUF failed");
                    }
                    return false;
            }

            uint8_t* rotate_dst = (uint8_t*)heap_caps_malloc(
                frame_.width * frame_.height * 2,
                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT | MALLOC_CAP_CACHE_ALIGNED);
            if (rotate_dst == nullptr) {
                ESP_LOGE(TAG, "Failed to allocate memory for rotate image");
                if (ioctl(video_fd_, VIDIOC_QBUF, &buf) != 0) {
                    ESP_LOGE(TAG, "Cleanup: VIDIOC_QBUF failed");
                }
                return false;
            }

            ppa_client_handle_t ppa_client = nullptr;
            ppa_client_config_t client_cfg = {
                .oper_type = PPA_OPERATION_SRM,
                .max_pending_trans_num = 1,
            };
            esp_err_t err = ppa_register_client(&client_cfg, &ppa_client);
            if (err != ESP_OK || ppa_client == nullptr) {
                ESP_LOGE(TAG, "ppa_register_client failed: %d", (int)err);
                heap_caps_free(rotate_dst);
                rotate_dst = nullptr;
                if (ioctl(video_fd_, VIDIOC_QBUF, &buf) != 0) {
                    ESP_LOGE(TAG, "Cleanup: VIDIOC_QBUF failed");
                }
                return false;
            }

            ppa_srm_rotation_angle_t ppa_angle = IMAGE_ROTATION_ANGLE;

            ppa_srm_oper_config_t srm_cfg = {};
            srm_cfg.in.buffer = (void*)rotate_src;
            srm_cfg.in.pic_w = sensor_width_;
            srm_cfg.in.pic_h = sensor_height_;
            srm_cfg.in.block_w = sensor_width_;
            srm_cfg.in.block_h = sensor_height_;
            srm_cfg.in.block_offset_x = 0;
            srm_cfg.in.block_offset_y = 0;
            srm_cfg.in.srm_cm = ppa_color_mode;

            srm_cfg.out.buffer = (void*)rotate_dst;
            srm_cfg.out.buffer_size = frame_.len;
            srm_cfg.out.pic_w = frame_.width;
            srm_cfg.out.pic_h = frame_.height;
            srm_cfg.out.block_offset_x = 0;
            srm_cfg.out.block_offset_y = 0;
            srm_cfg.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;

            // 等比例缩放 1.0
            srm_cfg.scale_x = 1.0f;
            srm_cfg.scale_y = 1.0f;
            srm_cfg.rotation_angle = ppa_angle;
            srm_cfg.mode = PPA_TRANS_MODE_BLOCKING;
            srm_cfg.user_data = nullptr;

            err = ppa_do_scale_rotate_mirror(ppa_client, &srm_cfg);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "ppa_do_scale_rotate_mirror failed: %d", (int)err);
                heap_caps_free(rotate_dst);
                rotate_dst = nullptr;
                (void)ppa_unregister_client(ppa_client);
                if (ioctl(video_fd_, VIDIOC_QBUF, &buf) != 0) {
                    ESP_LOGE(TAG, "Cleanup: VIDIOC_QBUF failed");
                }
                return false;
            }

            (void)ppa_unregister_client(ppa_client);

            frame_.data = rotate_dst;
            frame_.len = frame_.width * frame_.height * 2;
            frame_.format = V4L2_PIX_FMT_RGB565;
            heap_caps_free(rotate_src);
            rotate_src = nullptr;
#endif  // CONFIG_SOC_PPA_SUPPORTED
#endif  // CONFIG_XIAOZHI_ENABLE_ROTATE_CAMERA_IMAGE
        }

        if (ioctl(video_fd_, VIDIOC_QBUF, &buf) != 0) {
            ESP_LOGE(TAG, "VIDIOC_QBUF failed");
        }
    }

    if (!preview) {
        return true;
    }
    // 显示预览图片
    auto display = Board::GetInstance().GetDisplay();
    if (display != nullptr) {
        if (!frame_.data) {
            ESP_LOGE(TAG, "frame.data is null");
            return false;
        }
        uint16_t w = frame_.width;
        uint16_t h = frame_.height;
        size_t lvgl_image_size = frame_.len;
        size_t stride = ((w * 2) + 3) & ~3;  // 4字节对齐
        lv_color_format_t color_format = LV_COLOR_FORMAT_RGB565;
        uint8_t* data = nullptr;

        switch (frame_.format) {
            // WALL-E: the screen is 240 px wide and scales the preview to it, so a full-size RGB565 copy (960 KB at 800x600) is wasted PSRAM - and
            // with the JPEG encoder's two buffers after it, a photo with preview no longer fitted once the OV5640 replaced the 640x480 OV3660.
            // Every third pixel of every third row, converted by hand (full-range BT.601, what the JPEG encoder assumes too): 266x200 = 106 KB.
            case V4L2_PIX_FMT_YUYV:
            case V4L2_PIX_FMT_UYVY: {
                constexpr int kStep = 3;
                const bool yuyv = frame_.format == V4L2_PIX_FMT_YUYV;
                const uint16_t pw = (w / kStep) & ~1;
                const uint16_t ph = h / kStep;
                const size_t pstride = ((static_cast<size_t>(pw) * 2) + 3) & ~static_cast<size_t>(3);
                data = (uint8_t*)heap_caps_malloc(pstride * ph, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (data == nullptr) {
                    ESP_LOGE(TAG, "Failed to allocate memory for preview image");
                    return false;
                }
                const size_t src_stride = static_cast<size_t>(w) * 2;
                auto clamp8 = [](int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); };
                for (uint16_t y = 0; y < ph; ++y) {
                    const uint8_t* src_row = frame_.data + static_cast<size_t>(y) * kStep * src_stride;
                    uint16_t* dst_row = reinterpret_cast<uint16_t*>(data + y * pstride);
                    for (uint16_t x = 0; x < pw; ++x) {
                        const int sx = x * kStep;
                        const uint8_t* m = src_row + static_cast<size_t>(sx & ~1) * 2;   // the 4 bytes that hold pixels sx&~1 and sx|1
                        const int luma = yuyv ? m[(sx & 1) ? 2 : 0] : m[(sx & 1) ? 3 : 1];
                        const int u = (yuyv ? m[1] : m[0]) - 128;
                        const int v = (yuyv ? m[3] : m[2]) - 128;
                        const int r = clamp8(luma + ((359 * v) >> 8));
                        const int g = clamp8(luma - ((88 * u + 183 * v) >> 8));
                        const int b = clamp8(luma + ((454 * u) >> 8));
                        dst_row[x] = static_cast<uint16_t>(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
                    }
                }
                w = pw;
                h = ph;
                stride = pstride;
                lvgl_image_size = pstride * ph;
                break;
            }

            // LVGL 显示 YUV 系的图像似乎都有问题，暂时转换为 RGB565 显示
            case V4L2_PIX_FMT_YUV420:
            case V4L2_PIX_FMT_RGB24: {
                color_format = LV_COLOR_FORMAT_RGB565;
                data = (uint8_t*)heap_caps_malloc(w * h * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (data == nullptr) {
                    ESP_LOGE(TAG, "Failed to allocate memory for preview image");
                    return false;
                }
                esp_imgfx_color_convert_cfg_t convert_cfg = {
                    .in_res = {.width = static_cast<int16_t>(frame_.width),
                               .height = static_cast<int16_t>(frame_.height)},
                    .in_pixel_fmt = static_cast<esp_imgfx_pixel_fmt_t>(frame_.format),
                    .out_pixel_fmt = ESP_IMGFX_PIXEL_FMT_RGB565_LE,
                    .color_space_std = ESP_IMGFX_COLOR_SPACE_STD_BT601,
                };
                esp_imgfx_color_convert_handle_t convert_handle = nullptr;
                esp_imgfx_err_t err = esp_imgfx_color_convert_open(&convert_cfg, &convert_handle);
                if (err != ESP_IMGFX_ERR_OK || convert_handle == nullptr) {
                    ESP_LOGE(TAG, "esp_imgfx_color_convert_open failed");
                    heap_caps_free(data);
                    data = nullptr;
                    return false;
                }
                esp_imgfx_data_t convert_input_data = {
                    .data = frame_.data,
                    .data_len = frame_.len,
                };
                esp_imgfx_data_t convert_output_data = {
                    .data = data,
                    .data_len = static_cast<uint32_t>(w * h * 2),
                };
                err = esp_imgfx_color_convert_process(convert_handle, &convert_input_data,
                                                      &convert_output_data);
                if (err != ESP_IMGFX_ERR_OK) {
                    ESP_LOGE(TAG, "esp_imgfx_color_convert_process failed");
                    heap_caps_free(data);
                    data = nullptr;
                    esp_imgfx_color_convert_close(convert_handle);
                    convert_handle = nullptr;
                    return false;
                }
                esp_imgfx_color_convert_close(convert_handle);
                convert_handle = nullptr;
                lvgl_image_size = w * h * 2;
                break;
            }

            case V4L2_PIX_FMT_RGB565:
                data = (uint8_t*)heap_caps_malloc(w * h * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (data == nullptr) {
                    ESP_LOGE(TAG, "Failed to allocate memory for preview image");
                    return false;
                }
                memcpy(data, frame_.data, frame_.len);
                lvgl_image_size = frame_.len;  // fallthrough 时兼顾 YUYV 与 RGB565
                break;

#ifdef CONFIG_XIAOZHI_CAMERA_ALLOW_JPEG_INPUT
            case V4L2_PIX_FMT_JPEG: {
                uint8_t* out_data = nullptr;  // out data is allocated by jpeg_to_image
                size_t out_len = 0;
                size_t out_width = 0;
                size_t out_height = 0;
                size_t out_stride = 0;

                esp_err_t ret = jpeg_to_image(frame_.data, frame_.len, &out_data, &out_len,
                                              &out_width, &out_height, &out_stride);
                if (ret != ESP_OK) {
                    ESP_LOGE(TAG, "Failed to decode JPEG image: %d (%s)", (int)ret,
                             esp_err_to_name(ret));
                    if (out_data) {
                        heap_caps_free(out_data);
                        out_data = nullptr;
                    }
                    return false;
                }

                data = out_data;
                w = out_width;
                h = out_height;
                lvgl_image_size = out_len;
                stride = out_stride;
                break;
            }
#endif
            default:
                ESP_LOGE(TAG, "unsupported frame format: 0x%08lx", frame_.format);
                return false;
        }

        auto image =
            std::make_unique<LvglAllocatedImage>(data, lvgl_image_size, w, h, stride, color_format);
        display->SetPreviewImage(std::move(image));
    }
    return true;
}

bool EspVideo::SetAeLevel(int level) {
    if (video_fd_ < 0)
        return false;
    struct v4l2_ext_controls ctrls = {};
    struct v4l2_ext_control ctrl = {};
    ctrl.id = V4L2_CID_CAMERA_AE_LEVEL;
    ctrl.value = level;
    ctrls.ctrl_class = V4L2_CID_USER_CLASS;
    ctrls.count = 1;
    ctrls.controls = &ctrl;
    if (ioctl(video_fd_, VIDIOC_S_EXT_CTRLS, &ctrls) != 0) {
        ESP_LOGW(TAG, "set AE level %d failed (errno %d)", level, errno);
        return false;
    }
    ESP_LOGI(TAG, "AE level set to %d", level);
    return true;
}

bool EspVideo::SetHMirror(bool enabled) {
    if (video_fd_ < 0)
        return false;
    struct v4l2_ext_controls ctrls = {};
    struct v4l2_ext_control ctrl = {};
    ctrl.id = V4L2_CID_HFLIP;
    ctrl.value = enabled ? 1 : 0;
    ctrls.ctrl_class = V4L2_CTRL_CLASS_USER;
    ctrls.count = 1;
    ctrls.controls = &ctrl;
    if (ioctl(video_fd_, VIDIOC_S_EXT_CTRLS, &ctrls) != 0) {
        ESP_LOGE(TAG, "set HFLIP failed");
        return false;
    }
    return true;
}

bool EspVideo::SetVFlip(bool enabled) {
    if (video_fd_ < 0)
        return false;
    struct v4l2_ext_controls ctrls = {};
    struct v4l2_ext_control ctrl = {};
    ctrl.id = V4L2_CID_VFLIP;
    ctrl.value = enabled ? 1 : 0;
    ctrls.ctrl_class = V4L2_CTRL_CLASS_USER;
    ctrls.count = 1;
    ctrls.controls = &ctrl;
    if (ioctl(video_fd_, VIDIOC_S_EXT_CTRLS, &ctrls) != 0) {
        ESP_LOGE(TAG, "set VFLIP failed");
        return false;
    }
    return true;
}

/**
 * @brief 将摄像头捕获的图像发送到远程服务器进行AI分析和解释
 *
 * 该函数将当前摄像头缓冲区中的图像编码为JPEG格式，并通过HTTP POST请求
 * 以multipart/form-data的形式发送到指定的解释服务器。服务器将根据提供的
 * 问题对图像进行AI分析并返回结果。
 *
 * 实现特点：
 * - 使用独立线程编码JPEG，与主线程分离
 * - 采用分块传输编码(chunked transfer encoding)优化内存使用
 * - 通过队列机制实现编码线程和发送线程的数据同步
 * - 支持设备ID、客户端ID和认证令牌的HTTP头部配置
 *
 * @param question 要向AI提出的关于图像的问题，将作为表单字段发送
 * @return 成功时返回服务器的 JSON 响应，失败时返回可读错误信息
 *
 * @note 调用此函数前必须先调用SetExplainUrl()设置服务器URL
 * @note 函数会等待之前的编码线程完成后再开始新的处理
 * @warning 如果摄像头缓冲区为空或网络连接失败，将返回错误信息
 */
std::expected<std::string, std::string> EspVideo::Explain(const std::string& question) {
    if (explain_url_.empty()) {
        return std::unexpected("Image explain URL or token is not set");
    }

    // WALL-E: a bounded wait, not portMAX_DELAY, on every receive from this queue below. This
    // call runs on the main task (MCP tool calls are scheduled there), so without a bound, a
    // stalled JPEG encoder or sink callback wedges the entire assistant - not just the camera -
    // with no recovery except a power cycle. Typical encode time is ~500 ms per the comment
    // below, so 8 s is generous, not tight.
    constexpr TickType_t kJpegChunkTimeout = pdMS_TO_TICKS(8000);
    bool encoder_hung = false;

    // WALL-E: the picture is only needed for this call (the vision model gets its JPEG); release it on every way out, so ~1 MB of PSRAM is free again
    // while the robot is idle. Not when the encoder was abandoned (it may still read the pixels), and only if it is still the frame this call started with.
    // 24 Nov 2026: the picture is now taken OUT of frame_ at the start (see below) and owned by this call alone. Before, Explain read the shared frame_ while
    // other pictures (live looks, /api/photo) could free or replace it in between: the encoder was started on a null frame (core dump: encode_with_esp_new_jpeg,
    // src=0x0) after another capture had released it.
    struct OwnedFrame {
        uint8_t* data;
        const bool* hung;
        ~OwnedFrame() {
            if (data != nullptr && !*hung) {
                heap_caps_free(data);
            }
        }
    } owned{nullptr, &encoder_hung};

    // 创建局部的 JPEG 队列, 40 entries is about to store 512 * 40 = 20480 bytes of JPEG data
    QueueHandle_t jpeg_queue = xQueueCreate(40, sizeof(JpegChunk));
    if (jpeg_queue == nullptr) {
        ESP_LOGE(TAG, "Failed to create JPEG queue");
        return std::unexpected("Failed to create JPEG queue");
    }

    // WALL-E: the encoder thread belongs to the capture lock from here until it has been joined. Another picture (a live look from the greeter or the app,
    // /api/photo) used to be able to start in the middle: CaptureImpl() joins encoder_thread_ too, and a second join of the same thread throws
    // (EINVAL: "another task is already joining it"). Exceptions are off on this build, so that was an abort() - the robot restarted right after
    // "take a picture" (core dump of 24 Nov 2026: std::thread::join in Explain, called from the take_photo tool).
    std::unique_lock<std::mutex> encode_lock(capture_mutex_);
    if (encoder_thread_.joinable()) {
        encoder_thread_.join();   // assigning a new thread to a joinable one would std::terminate
    }

    // The picture the tool took (or the collage) is in frame_; another capture may have released or replaced it since: then take a fresh one (at most 3 tries).
    for (int attempt = 0; attempt < 3 && (frame_.data == nullptr || frame_.len == 0); ++attempt) {
        encode_lock.unlock();
        const bool taken = CaptureImpl(1, false);
        encode_lock.lock();
        if (!taken) {
            break;
        }
    }
    if (frame_.data == nullptr || frame_.len == 0) {
        vQueueDelete(jpeg_queue);
        return std::unexpected("Failed to capture photo");
    }
    // Take it out of frame_: from here on nobody else can free it under the encoder.
    owned.data = frame_.data;
    const size_t pic_len = frame_.len;
    const uint16_t pic_w = frame_.width ? frame_.width : 320;
    const uint16_t pic_h = frame_.height ? frame_.height : 240;
    const v4l2_pix_fmt_t pic_fmt = frame_.format;
    frame_.data = nullptr;
    frame_.len = 0;

    // We spawn a thread to encode the image to JPEG using optimized encoder (cost about 500ms and
    // 8KB SRAM)
    encoder_thread_ = std::thread([jpeg_queue, pic = owned.data, pic_len, pic_w, pic_h, pic_fmt]() {
        bool ok = image_to_jpeg_cb(
            pic, pic_len, pic_w, pic_h, pic_fmt, 90,
            [](void* arg, size_t index, const void* data, size_t len) -> size_t {
                auto jpeg_queue = static_cast<QueueHandle_t>(arg);
                JpegChunk chunk = {.data = nullptr, .len = len};
                if (index == 0 && data != nullptr && len > 0) {
                    chunk.data = (uint8_t*)heap_caps_aligned_alloc(
                        16, len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                    if (chunk.data == nullptr) {
                        ESP_LOGE(TAG, "Failed to allocate %zu bytes for JPEG chunk", len);
                        chunk.len = 0;
                    } else {
                        memcpy(chunk.data, data, len);
                    }
                } else {
                    chunk.len = 0;  // Sentinel or error
                }
                xQueueSend(jpeg_queue, &chunk, portMAX_DELAY);
                return len;
            },
            jpeg_queue);

        if (!ok) {
            JpegChunk chunk = {.data = nullptr, .len = 0};
            xQueueSend(jpeg_queue, &chunk, portMAX_DELAY);
        }
    });

    // WALL-E: on a timeout the encoder thread is detached instead of joined (it may still be
    // running) and jpeg_queue is deliberately left undeleted (never vQueueDelete'd), since the
    // detached thread's sink callback may still xQueueSend into it. A single leaked queue
    // handle on this rare, abnormal path is far safer than a use-after-free on it.
    auto drain_jpeg_queue = [this, jpeg_queue, &encoder_hung, &encode_lock, kJpegChunkTimeout]() {
        JpegChunk chunk;
        while (true) {
            if (xQueueReceive(jpeg_queue, &chunk, kJpegChunkTimeout) != pdPASS) {
                ESP_LOGE(TAG, "JPEG encoder did not respond in time; abandoning it");
                encoder_hung = true;
                encoder_thread_.detach();
                encode_lock.unlock();
                return;
            }
            if (chunk.data != nullptr) {
                heap_caps_free(chunk.data);
            } else {
                break;
            }
        }
        encoder_thread_.join();
        vQueueDelete(jpeg_queue);
        encode_lock.unlock();
    };

    auto network = Board::GetInstance().GetNetwork();
    auto http = network->CreateHttp(3);
    http->SetTimeout(15000);  // WALL-E: explicit and tighter than the 30 s library default
    // 构造multipart/form-data请求体
    std::string boundary = "----ESP32_CAMERA_BOUNDARY";

    // 配置HTTP客户端，使用分块传输编码
    http->SetHeader("Device-Id", SystemInfo::GetMacAddress().c_str());
    http->SetHeader("Client-Id", Board::GetInstance().GetUuid().c_str());
    if (!explain_token_.empty()) {
        http->SetHeader("Authorization", "Bearer " + explain_token_);
    }
    http->SetHeader("Content-Type", "multipart/form-data; boundary=" + boundary);
    http->SetHeader("Transfer-Encoding", "chunked");
    freeze_guard::Step("photo: connecting to the vision server");
    if (auto opened = http->Open("POST", explain_url_); !opened) {
        ESP_LOGE(TAG, "Failed to connect to explain URL: %s", opened.error().ToString().c_str());
        drain_jpeg_queue();
        return std::unexpected("Failed to connect to explain URL");
    }

    auto write_or_fail = [&http](const char* data, size_t size) -> bool {
        if (auto written = http->Write(data, size); !written) {
            ESP_LOGE(TAG, "Failed to upload photo: %s", written.error().ToString().c_str());
            return true;
        }
        return false;
    };

    {
        // 第一块：question字段
        std::string question_field;
        question_field += "--" + boundary + "\r\n";
        question_field += "Content-Disposition: form-data; name=\"question\"\r\n";
        question_field += "\r\n";
        question_field += question + "\r\n";
        if (write_or_fail(question_field.c_str(), question_field.size())) {
            drain_jpeg_queue();
            http->Close();
            return std::unexpected("Failed to upload photo");
        }
    }
    {
        // 第二块：文件字段头部
        std::string file_header;
        file_header += "--" + boundary + "\r\n";
        file_header += "Content-Disposition: form-data; name=\"file\"; filename=\"camera.jpg\"\r\n";
        file_header += "Content-Type: image/jpeg\r\n";
        file_header += "\r\n";
        if (write_or_fail(file_header.c_str(), file_header.size())) {
            drain_jpeg_queue();
            http->Close();
            return std::unexpected("Failed to upload photo");
        }
    }

    // 第三块：JPEG数据
    freeze_guard::Step("photo: uploading");
    size_t total_sent = 0;
    bool saw_terminator = false;
    while (true) {
        JpegChunk chunk;
        if (xQueueReceive(jpeg_queue, &chunk, kJpegChunkTimeout) != pdPASS) {
            ESP_LOGE(TAG, "JPEG encoder did not respond in time; abandoning it");
            encoder_hung = true;
            encoder_thread_.detach();
            break;
        }
        if (chunk.data == nullptr) {
            saw_terminator = true;
            break;  // The last chunk
        }
        const bool write_failed = write_or_fail((const char*)chunk.data, chunk.len);
        heap_caps_free(chunk.data);
        if (write_failed) {
            drain_jpeg_queue();
            http->Close();
            return std::unexpected("Failed to upload photo");
        }
        total_sent += chunk.len;
    }
    if (!encoder_hung) {
        // Wait for the encoder thread to finish
        encoder_thread_.join();
        // 清理队列
        vQueueDelete(jpeg_queue);
    }
    if (encode_lock.owns_lock()) {
        encode_lock.unlock();   // the encoder is joined or abandoned: other pictures may be taken while the answer is awaited
    }
    // WALL-E: if encoder_hung, jpeg_queue is deliberately left undeleted (see drain_jpeg_queue).

    if (encoder_hung || !saw_terminator || total_sent == 0) {
        ESP_LOGE(TAG, "JPEG encoder failed, hung, or produced empty output");
        http->Close();
        return std::unexpected("Failed to encode image to JPEG");
    }

    {
        // 第四块：multipart尾部
        std::string multipart_footer;
        multipart_footer += "\r\n--" + boundary + "--\r\n";
        if (write_or_fail(multipart_footer.c_str(), multipart_footer.size())) {
            http->Close();
            return std::unexpected("Failed to upload photo");
        }
    }
    // 结束块
    if (write_or_fail("", 0)) {
        http->Close();
        return std::unexpected("Failed to upload photo");
    }

    freeze_guard::Step("photo: waiting for the answer");
    auto status_code = http->GetStatusCode();
    if (!status_code) {
        ESP_LOGE(TAG, "Failed to read HTTP status: %s", status_code.error().ToString().c_str());
        http->Close();
        return std::unexpected("Failed to upload photo");
    }
    if (*status_code != 200) {
        ESP_LOGE(TAG, "Failed to upload photo, status code: %d", *status_code);
        http->Close();
        return std::unexpected("Failed to upload photo");
    }

    std::string result = http->ReadAll();
    http->Close();

    // Get remain task stack size
    size_t remain_stack_size = uxTaskGetStackHighWaterMark(nullptr);
    ESP_LOGI(
        TAG,
        "Explain image size=%d bytes, compressed size=%d, remain stack size=%d, question=%s\n%s",
        (int)frame_.len, (int)total_sent, (int)remain_stack_size, question.c_str(), result.c_str());
    return result;
}
