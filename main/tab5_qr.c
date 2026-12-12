/* M5Stack Tab5 camera QR scanner for WireGuard configuration.
 *
 * Camera: SC202CS over MIPI-CSI, managed by esp_video (RGB565 output).
 * Decoder: quirc (vendored under components/quirc).
 *
 * SPDX-License-Identifier: MIT
 */
#include "sdkconfig.h"
#include "tab5_qr.h"

#if CONFIG_IDF_TARGET_ESP32P4

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <linux/videodev2.h>

#include "bsp/m5stack_tab5.h"
#include "esp_heap_caps.h"
#include "esp_lvgl_port.h"
#include "esp_log.h"
#include "esp_system.h"
#include "wifi_config.h"
#include "esp_video_device.h"
#include "esp_video_init.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "quirc.h"
#include "vpn_config.h"

static const char *TAG = "tab5_qr";

#define QR_CAM_W 1280
#define QR_CAM_H 720
#define QR_BUFS  2

typedef struct {
    void *start;
    size_t length;
} qr_buf_t;

static int s_fd = -1;
static bool s_video_inited;
static int s_w, s_h, s_stride;
static int s_sx[TAB5_QR_PREVIEW_H];
static int s_sy[TAB5_QR_PREVIEW_W];
static int s_map_w, s_map_h;
static qr_buf_t s_bufs[QR_BUFS];
static uint16_t *s_preview;
static struct quirc *s_quirc;
static volatile bool s_run;
static TaskHandle_t s_task;
static lv_obj_t *s_canvas;
static lv_obj_t *s_status;

uint16_t *tab5_qr_preview_buffer(void)
{
    if (s_preview == NULL) {
        s_preview = heap_caps_malloc(TAB5_QR_PREVIEW_W * TAB5_QR_PREVIEW_H * 2,
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    return s_preview;
}

static void qr_status(const char *text)
{
    bsp_display_lock(0);
    if (s_status != NULL) {
        lv_label_set_text(s_status, text);
    }
    bsp_display_unlock();
}

static bool qr_camera_init(void)
{
    if (s_fd >= 0) {
        return true;
    }

    bsp_cam_osc_init();

    esp_video_init_csi_config_t csi = {
        .sccb_config = {
            .init_sccb = false,
            .i2c_handle = bsp_i2c_get_handle(),
            .freq = 400000,
        },
        .reset_pin = -1,
        .pwdn_pin = -1,
    };
    esp_video_init_config_t cfg = {
        .csi = &csi,
    };

    if (!s_video_inited) {
        esp_err_t err = esp_video_init(&cfg);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            ESP_LOGE(TAG, "esp_video_init failed: %s", esp_err_to_name(err));
            return false;
        }
        s_video_inited = true;
        ESP_LOGI(TAG, "esp_video_init ok (default IPA / auto AWB+AGC)");
    }

    int fd = open(ESP_VIDEO_MIPI_CSI_DEVICE_NAME, O_RDONLY);
    if (fd < 0) {
        ESP_LOGE(TAG, "open %s failed errno=%d", ESP_VIDEO_MIPI_CSI_DEVICE_NAME, errno);
        return false;
    }

    struct v4l2_format cur;
    memset(&cur, 0, sizeof(cur));
    cur.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd, VIDIOC_G_FMT, &cur) != 0) {
        ESP_LOGE(TAG, "VIDIOC_G_FMT failed errno=%d", errno);
        close(fd);
        return false;
    }
    ESP_LOGI(TAG, "default format %ux%u pixfmt=0x%08x bpl=%u",
             cur.fmt.pix.width, cur.fmt.pix.height,
             cur.fmt.pix.pixelformat, cur.fmt.pix.bytesperline);

    /* Match the M5Stack demo: keep the sensor's default resolution and only
     * request RGB565.  Reusing the G_FMT structure with a non-zero bytesperline
     * makes some ISP drivers return EINVAL for S_FMT. */
    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = cur.fmt.pix.width;
    fmt.fmt.pix.height = cur.fmt.pix.height;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_RGB565;
    if (ioctl(fd, VIDIOC_S_FMT, &fmt) != 0) {
        ESP_LOGE(TAG, "VIDIOC_S_FMT RGB565 %ux%u failed errno=%d",
                 fmt.fmt.pix.width, fmt.fmt.pix.height, errno);
        close(fd);
        return false;
    }
    if (ioctl(fd, VIDIOC_G_FMT, &fmt) != 0) {
        ESP_LOGE(TAG, "VIDIOC_G_FMT(2) failed errno=%d", errno);
        close(fd);
        return false;
    }

    s_w = fmt.fmt.pix.width;
    s_h = fmt.fmt.pix.height;
    s_stride = fmt.fmt.pix.bytesperline ? (int)(fmt.fmt.pix.bytesperline / 2) : s_w;
    ESP_LOGI(TAG, "camera %dx%d stride=%d pixfmt=0x%08x", s_w, s_h, s_stride, fmt.fmt.pix.pixelformat);

    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = QR_BUFS;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (ioctl(fd, VIDIOC_REQBUFS, &req) != 0) {
        ESP_LOGE(TAG, "VIDIOC_REQBUFS failed errno=%d", errno);
        close(fd);
        return false;
    }

    for (int i = 0; i < QR_BUFS; i++) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (ioctl(fd, VIDIOC_QUERYBUF, &buf) != 0) {
            ESP_LOGE(TAG, "VIDIOC_QUERYBUF failed errno=%d", errno);
            close(fd);
            return false;
        }
        s_bufs[i].length = buf.length;
        s_bufs[i].start = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, buf.m.offset);
        if (s_bufs[i].start == (void *)-1) {
            ESP_LOGE(TAG, "mmap failed errno=%d", errno);
            close(fd);
            return false;
        }
        if (ioctl(fd, VIDIOC_QBUF, &buf) != 0) {
            ESP_LOGE(TAG, "VIDIOC_QBUF failed errno=%d", errno);
            close(fd);
            return false;
        }
    }

    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd, VIDIOC_STREAMON, &type) != 0) {
        ESP_LOGE(TAG, "VIDIOC_STREAMON failed errno=%d", errno);
        close(fd);
        return false;
    }

    s_fd = fd;
    return true;
}

static bool qr_decode_pass(const uint8_t *frame, bool mirror, char *out, size_t out_len)
{
    int qw = 0, qh = 0;
    uint8_t *img = quirc_begin(s_quirc, &qw, &qh);
    if (img == NULL) {
        return false;
    }

    const uint16_t *p = (const uint16_t *)frame;
    for (int y = 0; y < qh; y++) {
        const uint16_t *src = p + (size_t)y * s_stride;
        uint8_t *dst = img + (size_t)y * qw;
        for (int x = 0; x < qw; x++) {
            int sx = mirror ? (qw - 1 - x) : x;
            uint16_t v = src[sx];
            uint32_t r = ((v >> 11) & 0x1F) << 3;
            uint32_t g = ((v >> 5) & 0x3F) << 2;
            uint32_t b = (v & 0x1F) << 3;
            dst[x] = (uint8_t)((r * 77 + g * 150 + b * 29) >> 8);
        }
    }

    quirc_end(s_quirc);
    int n = quirc_count(s_quirc);
    for (int i = 0; i < n; i++) {
        struct quirc_code code;
        struct quirc_data data;
        quirc_extract(s_quirc, i, &code);
        quirc_decode_error_t err = quirc_decode(&code, &data);
        if (err == QUIRC_SUCCESS) {
            size_t len = data.payload_len;
            if (len >= out_len) {
                len = out_len - 1;
            }
            memcpy(out, data.payload, len);
            out[len] = '\0';
            return true;
        }
    }
    return false;
}

static bool qr_decode_frame(const uint8_t *frame, char *out, size_t out_len)
{
    if (s_quirc == NULL) {
        s_quirc = quirc_new();
        if (s_quirc == NULL) {
            return false;
        }
    }
    if (quirc_resize(s_quirc, s_w, s_h) != 0) {
        return false;
    }

    if (qr_decode_pass(frame, false, out, out_len)) {
        return true;
    }
    /* The sensor image can be mirrored on Tab5; quirc handles rotation but
     * not mirroring, so retry with a horizontally flipped grayscale image. */
    return qr_decode_pass(frame, true, out, out_len);
}

static void qr_task(void *arg)
{
    (void)arg;

    if (!qr_camera_init()) {
        qr_status("Camera init failed");
        s_run = false;
        s_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    qr_status("Point the back camera at the WireGuard QR code");

    int last_decode = 0;
    while (s_run) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        if (ioctl(s_fd, VIDIOC_DQBUF, &buf) != 0) {
            qr_status("Camera capture failed");
            break;
        }

        const uint8_t *frame = s_bufs[buf.index].start;

        if (s_preview != NULL && s_w > 0 && s_h > 0) {
            if (s_map_w != s_w || s_map_h != s_h) {
                for (int dy = 0; dy < TAB5_QR_PREVIEW_H; dy++) {
                    s_sx[dy] = (int)((int64_t)dy * s_w / TAB5_QR_PREVIEW_H);
                }
                for (int dx = 0; dx < TAB5_QR_PREVIEW_W; dx++) {
                    s_sy[dx] = (int)((int64_t)(TAB5_QR_PREVIEW_W - 1 - dx) * s_h / TAB5_QR_PREVIEW_W);
                }
                s_map_w = s_w;
                s_map_h = s_h;
            }
            const uint16_t *src = (const uint16_t *)frame;
            for (int dy = 0; dy < TAB5_QR_PREVIEW_H; dy++) {
                int sx = s_sx[dy];
                uint16_t *dst = s_preview + (size_t)dy * TAB5_QR_PREVIEW_W;
                for (int dx = 0; dx < TAB5_QR_PREVIEW_W; dx++) {
                    dst[dx] = src[(size_t)s_sy[dx] * s_stride + sx];
                }
            }
            bsp_display_lock(0);
            if (s_canvas != NULL) {
                lv_obj_invalidate(s_canvas);
            }
            bsp_display_unlock();
        }

        int now = xTaskGetTickCount() * portTICK_PERIOD_MS;
        if (now - last_decode > 500) {
            last_decode = now;
            char cfg[4096];
            if (qr_decode_frame(frame, cfg, sizeof(cfg))) {
                qr_status("QR found, importing...");
                if (vpn_import_conf(cfg) == ESP_OK) {
                    set_config_param_int("vpn_enabled", 1);
                    esp_restart();
                } else {
                    qr_status("QR is not a WireGuard config");
                }
            }
        }

        ioctl(s_fd, VIDIOC_QBUF, &buf);
    }

    s_task = NULL;
    vTaskDelete(NULL);
}

void tab5_qr_start(lv_obj_t *canvas, lv_obj_t *status)
{
    if (s_task != NULL) {
        return;
    }

    bsp_display_lock(0);
    s_canvas = canvas;
    s_status = status;
    bsp_display_unlock();

    s_run = true;
    if (xTaskCreate(qr_task, "tab5_qr", 24576, NULL, 5, &s_task) != pdPASS) {
        s_task = NULL;
        s_run = false;
        bsp_display_lock(0);
        s_canvas = NULL;
        s_status = NULL;
        bsp_display_unlock();
    }
}

void tab5_qr_stop(void)
{
    s_run = false;
    bsp_display_lock(0);
    s_canvas = NULL;
    s_status = NULL;
    bsp_display_unlock();
}

#else

uint16_t *tab5_qr_preview_buffer(void) { return NULL; }
void tab5_qr_start(lv_obj_t *canvas, lv_obj_t *status) { (void)canvas; (void)status; }
void tab5_qr_stop(void) {}

#endif
