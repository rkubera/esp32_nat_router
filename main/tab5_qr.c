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
#include "driver/ppa.h"
#include "esp_lvgl_port.h"
#include "esp_log.h"
#include "esp_system.h"
#include "wifi_config.h"
#include "esp_video_device.h"
#include "esp_video_init.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "quirc.h"
#include "esp_codec_dev.h"
#include <math.h>
#include "vpn_config.h"
#include "tab5_zxing.h"
#include "tab5_ui.h"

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
static TaskHandle_t s_decode_task;
static ppa_client_handle_t s_ppa;
static bool s_ppa_inited;
static uint8_t *s_decode_buf;
static uint8_t *s_zx_buf;
static uint8_t *s_zx_full;
static volatile bool s_decode_pending;
static lv_obj_t *s_canvas;
static lv_obj_t *s_status;
static esp_codec_dev_handle_t s_spk;

uint16_t *tab5_qr_preview_buffer(void)
{
    if (s_preview == NULL) {
        s_preview = heap_caps_aligned_alloc(64, TAB5_QR_PREVIEW_W * TAB5_QR_PREVIEW_H * 2,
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

static void beep_init(void)
{
    if (s_spk != NULL) {
        return;
    }
    s_spk = bsp_audio_codec_speaker_init();
    if (s_spk == NULL) {
        ESP_LOGW(TAG, "speaker init failed");
        return;
    }
    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = 16,
        .channel = 2,
        .sample_rate = 16000,
        .channel_mask = 0,
    };
    if (esp_codec_dev_open(s_spk, &fs) != ESP_OK) {
        ESP_LOGW(TAG, "speaker open failed");
        s_spk = NULL;
        return;
    }
    esp_codec_dev_set_out_vol(s_spk, 70);
}

static void beep_play(int ms, int freq)
{
    if (s_spk == NULL) {
        return;
    }
    int samples = 16000 * ms / 1000;
    int16_t *buf = heap_caps_malloc(samples * 2 * sizeof(int16_t),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        return;
    }
    for (int i = 0; i < samples; i++) {
        int16_t v = (int16_t)(sinf(2.0f * 3.1415926f * freq * i / 16000.0f) * 9000.0f);
        buf[i * 2] = v;
        buf[i * 2 + 1] = v;
    }
    esp_codec_dev_write(s_spk, buf, samples * 2 * sizeof(int16_t));
    free(buf);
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

    if (s_decode_buf == NULL) {
        s_decode_buf = heap_caps_aligned_alloc(64, (size_t)s_stride * s_h * 2,
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        ESP_LOGI(TAG, "decode buffer %p (%u bytes)", s_decode_buf,
                 (unsigned)((size_t)s_stride * s_h * 2));
    }
    if (s_zx_buf == NULL) {
        s_zx_buf = heap_caps_aligned_alloc(64, 640 * 360, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        ESP_LOGI(TAG, "zxing buffer %p", s_zx_buf);
    }
    if (s_zx_full == NULL) {
        s_zx_full = heap_caps_aligned_alloc(64, (size_t)s_w * s_h, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        ESP_LOGI(TAG, "zxing full buffer %p", s_zx_full);
    }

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

static bool qr_decode_pass(const uint8_t *frame, int x0, int y0, int w, int h,
                           bool mirror, bool green, char *out, size_t out_len)
{
    int qw = 0, qh = 0;
    uint8_t *img = quirc_begin(s_quirc, &qw, &qh);
    if (img == NULL) {
        return false;
    }

    const uint16_t *p = (const uint16_t *)frame;
    for (int y = 0; y < h; y++) {
        const uint16_t *src = p + (size_t)(y0 + y) * s_stride + x0;
        uint8_t *dst = img + (size_t)y * qw;
        for (int x = 0; x < w; x++) {
            int sx = mirror ? (w - 1 - x) : x;
            uint16_t v = src[sx];
            if (green) {
                dst[x] = (uint8_t)(((v >> 5) & 0x3F) << 2);
            } else {
                uint32_t r = ((v >> 11) & 0x1F) << 3;
                uint32_t g = ((v >> 5) & 0x3F) << 2;
                uint32_t b = (v & 0x1F) << 3;
                dst[x] = (uint8_t)((r * 77 + g * 150 + b * 29) >> 8);
            }
        }
    }

    quirc_end(s_quirc);
    int n = quirc_count(s_quirc);
    if (n > 0) {
        ESP_LOGI(TAG, "decoder: %d candidate(s) in %dx%d at %d,%d", n, w, h, x0, y0);
    }
    for (int i = 0; i < n; i++) {
        struct quirc_code code;
        struct quirc_data data;
        quirc_extract(s_quirc, i, &code);
        quirc_decode_error_t err = quirc_decode(&code, &data);
        if (err != QUIRC_SUCCESS) {
            quirc_flip(&code);
            err = quirc_decode(&code, &data);
        }
        if (err == QUIRC_SUCCESS) {
            size_t len = data.payload_len;
            if (len >= out_len) {
                len = out_len - 1;
            }
            memcpy(out, data.payload, len);
            out[len] = '\0';
            ESP_LOGI(TAG, "QR decoded: %u bytes", (unsigned)len);
            return true;
        }
        ESP_LOGW(TAG, "candidate %d decode failed: %s", i, quirc_strerror(err));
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

    /* The UI asks the user to put the code in the center box, so try the
     * centered 640x640 crop first. */
    if (s_w >= 640 && s_h >= 640) {
        int x0 = (s_w - 640) / 2;
        int y0 = (s_h - 640) / 2;
        if (quirc_resize(s_quirc, 640, 640) == 0) {
            if (qr_decode_pass(frame, x0, y0, 640, 640, false, false, out, out_len) ||
                qr_decode_pass(frame, x0, y0, 640, 640, true, false, out, out_len) ||
                qr_decode_pass(frame, x0, y0, 640, 640, false, true, out, out_len) ||
                qr_decode_pass(frame, x0, y0, 640, 640, true, true, out, out_len)) {
                return true;
            }
        }
    }

    /* Fall back to the full frame. */
    if (quirc_resize(s_quirc, s_w, s_h) == 0) {
        if (qr_decode_pass(frame, 0, 0, s_w, s_h, false, false, out, out_len) ||
            qr_decode_pass(frame, 0, 0, s_w, s_h, true, false, out, out_len) ||
            qr_decode_pass(frame, 0, 0, s_w, s_h, false, true, out, out_len) ||
            qr_decode_pass(frame, 0, 0, s_w, s_h, true, true, out, out_len)) {
            return true;
        }
    }
    return false;
}

static void zxing_fill(const uint8_t *raw, bool mirror)
{
    if (s_zx_buf == NULL || s_w != 1280 || s_h != 720) {
        return;
    }
    const uint16_t *p = (const uint16_t *)raw;
    for (int y = 0; y < 360; y++) {
        int sy = y * 2;
        for (int x = 0; x < 640; x++) {
            int sx = mirror ? (s_w - 2 - x * 2) : (x * 2);
            uint32_t sum = 0;
            for (int yy = 0; yy < 2; yy++) {
                const uint16_t *row = p + (size_t)(sy + yy) * s_stride + sx;
                for (int xx = 0; xx < 2; xx++) {
                    uint16_t v = row[xx];
                    uint32_t r = ((v >> 11) & 0x1F) << 3;
                    uint32_t g = ((v >> 5) & 0x3F) << 2;
                    uint32_t b = (v & 0x1F) << 3;
                    sum += (r * 77 + g * 150 + b * 29) >> 8;
                }
            }
            s_zx_buf[y * 640 + x] = (uint8_t)(sum / 4);
        }
    }
}

static bool zxing_try(const uint8_t *raw, bool mirror, char *out, size_t out_len)
{
    zxing_fill(raw, mirror);
    return tab5_zxing_decode(s_zx_buf, 640, 360, out, out_len) > 0;
}

static int qr_sharpness(void)
{
    if (s_zx_buf == NULL) return 0;
    uint32_t sum = 0;
    uint32_t n = 0;
    for (int y = 1; y < 360; y += 2) {
        const uint8_t *r = s_zx_buf + (size_t)y * 640;
        const uint8_t *p = s_zx_buf + (size_t)(y - 1) * 640;
        for (int x = 1; x < 640; x += 2) {
            sum += (uint32_t)abs((int)r[x] - (int)r[x - 1]);
            sum += (uint32_t)abs((int)r[x] - (int)p[x]);
            n += 2;
        }
    }
    if (n == 0) return 0;
    int avg = (int)(sum / n);
    int score = avg * 4;
    if (score > 100) score = 100;
    return score;
}

static bool zxing_try_full(const uint8_t *raw, bool mirror, char *out, size_t out_len)
{
    if (s_zx_full == NULL || s_w <= 0 || s_h <= 0) {
        return false;
    }
    const uint16_t *p = (const uint16_t *)raw;
    uint8_t lo = 255, hi = 0;
    for (int y = 0; y < s_h; y++) {
        const uint16_t *row = p + (size_t)y * s_stride;
        uint8_t *dst = s_zx_full + (size_t)y * s_w;
        for (int x = 0; x < s_w; x++) {
            uint16_t v = row[mirror ? (s_w - 1 - x) : x];
            uint32_t r = ((v >> 11) & 0x1F) << 3;
            uint32_t g = ((v >> 5) & 0x3F) << 2;
            uint32_t b = (v & 0x1F) << 3;
            uint8_t lum = (uint8_t)((r * 77 + g * 150 + b * 29) >> 8);
            dst[x] = lum;
            if (lum < lo) lo = lum;
            if (lum > hi) hi = lum;
        }
    }
    if (hi > lo + 8) {
        int range = hi - lo;
        size_t n = (size_t)s_w * s_h;
        for (size_t i = 0; i < n; i++) {
            s_zx_full[i] = (uint8_t)(((int)s_zx_full[i] - lo) * 255 / range);
        }
    }
    return tab5_zxing_decode(s_zx_full, s_w, s_h, out, out_len) > 0;
}

/* Dump the exact frames that the decoder sees, as raw binary over the USB
 * console, so they can be decoded offline on a workstation. */
static void qr_decode_task(void *arg)
{
    (void)arg;
    while (s_run) {
        if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(200)) == 0) {
            continue;
        }
        if (!s_run) {
            break;
        }
        if (s_decode_pending && s_decode_buf != NULL) {
            char cfg[4096];
            ESP_LOGI(TAG, "zxing decode attempt");
            zxing_fill(s_decode_buf, false);
            int sharp = qr_sharpness();
            char smsg[64];
            snprintf(smsg, sizeof(smsg), "Sharpness %d/100 - adjust distance", sharp);
            qr_status(smsg);
            bool ok = zxing_try_full(s_decode_buf, false, cfg, sizeof(cfg));
            if (!ok) {
                ok = zxing_try_full(s_decode_buf, true, cfg, sizeof(cfg));
            }
            if (!ok) {
                ok = zxing_try(s_decode_buf, false, cfg, sizeof(cfg));
            }
            if (!ok) {
                ok = zxing_try(s_decode_buf, true, cfg, sizeof(cfg));
            }
            if (ok) {
                size_t plen = strlen(cfg);
                ESP_LOGI(TAG, "QR payload %u bytes", (unsigned)plen);
                qr_status("QR read, importing...");
                esp_err_t ierr = vpn_import_conf(cfg);
                if (ierr == ESP_OK) {
                    /* Long, clearly different from the short focus ticks. */
                    beep_play(800, 2500);
                    vTaskDelay(pdMS_TO_TICKS(600));
                    /* Apply the new tunnel in place; no reboot. */
                    s_run = false;
                    tab5_vpn_apply_async();
                } else {
                    ESP_LOGE(TAG, "vpn_import_conf failed: %s", esp_err_to_name(ierr));
                    beep_play(600, 350);
                    qr_status("QR is not a valid WireGuard config");
                }
            } else {
                ESP_LOGI(TAG, "zxing: no QR in this frame");
            }
            s_decode_pending = false;
        }
    }
    s_decode_task = NULL;
    s_decode_pending = false;
    vTaskDelete(NULL);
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
    int last_focus_beep = 0;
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
            if (!s_ppa_inited) {
                ppa_client_config_t pc = {
                    .oper_type = PPA_OPERATION_SRM,
                    .max_pending_trans_num = 1,
                };
                if (ppa_register_client(&pc, &s_ppa) == ESP_OK) {
                    s_ppa_inited = true;
                }
            }

            if (s_ppa_inited) {
                ppa_srm_oper_config_t pc = { 0 };
                pc.in.buffer = (void *)frame;
                pc.in.pic_w = s_w;
                pc.in.pic_h = s_h;
                pc.in.block_w = s_w;
                pc.in.block_h = s_h;
                pc.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
                pc.out.buffer = s_preview;
                pc.out.buffer_size = TAB5_QR_PREVIEW_W * TAB5_QR_PREVIEW_H * 2;
                pc.out.pic_w = TAB5_QR_PREVIEW_W;
                pc.out.pic_h = TAB5_QR_PREVIEW_H;
                pc.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
                pc.rotation_angle = PPA_SRM_ROTATION_ANGLE_270;
                pc.scale_x = 0.5f;
                pc.scale_y = 0.5f;
                pc.mode = PPA_TRANS_MODE_BLOCKING;
                if (ppa_do_scale_rotate_mirror(s_ppa, &pc) != ESP_OK) {
                    /* fall back to the CPU path below */
                    for (int dy = 0; dy < TAB5_QR_PREVIEW_H; dy++) {
                        int sx = (int)((int64_t)dy * s_w / TAB5_QR_PREVIEW_H);
                        uint16_t *dst = s_preview + (size_t)dy * TAB5_QR_PREVIEW_W;
                        for (int dx = 0; dx < TAB5_QR_PREVIEW_W; dx++) {
                            int sy = (int)((int64_t)(TAB5_QR_PREVIEW_W - 1 - dx) * s_h / TAB5_QR_PREVIEW_W);
                            dst[dx] = ((const uint16_t *)frame)[(size_t)sy * s_stride + sx];
                        }
                    }
                }
            } else {
                for (int dy = 0; dy < TAB5_QR_PREVIEW_H; dy++) {
                    int sx = (int)((int64_t)dy * s_w / TAB5_QR_PREVIEW_H);
                    uint16_t *dst = s_preview + (size_t)dy * TAB5_QR_PREVIEW_W;
                    for (int dx = 0; dx < TAB5_QR_PREVIEW_W; dx++) {
                        int sy = (int)((int64_t)(TAB5_QR_PREVIEW_W - 1 - dx) * s_h / TAB5_QR_PREVIEW_W);
                        dst[dx] = ((const uint16_t *)frame)[(size_t)sy * s_stride + sx];
                    }
                }
            }

            bsp_display_lock(0);
            if (s_canvas != NULL) {
                lv_obj_invalidate(s_canvas);
            }
            bsp_display_unlock();
        }

        /* Hand a raw frame copy to the decoder task; never block the preview. */
        if (s_decode_buf != NULL && !s_decode_pending) {
            int now = xTaskGetTickCount() * portTICK_PERIOD_MS;
            if (now - last_decode > 500) {
                last_decode = now;
                memcpy(s_decode_buf, frame, (size_t)s_stride * s_h * 2);
                s_decode_pending = true;
                if (s_decode_task) {
                    xTaskNotifyGive(s_decode_task);
                }
            }
        }

        int tnow = xTaskGetTickCount() * portTICK_PERIOD_MS;
        if (tnow - last_focus_beep > 600) {
            last_focus_beep = tnow;
            int sharp = qr_sharpness();
            if (sharp >= 15) {
                beep_play(15, 500 + sharp * 8);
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

    beep_init();
    beep_play(120, 1000);
    vTaskDelay(pdMS_TO_TICKS(150));
    s_run = true;
    if (s_decode_task == NULL) {
        size_t stack = 65536;
        BaseType_t r = pdFAIL;
        while (stack >= 32768) {
            r = xTaskCreatePinnedToCore(qr_decode_task, "qr_decode", stack, NULL, 4, &s_decode_task, 0);
            if (r == pdPASS) {
                ESP_LOGI(TAG, "decode task started, stack=%u", (unsigned)stack);
                break;
            }
            stack /= 2;
        }
        if (r != pdPASS) {
            ESP_LOGE(TAG, "failed to create decode task");
            s_decode_task = NULL;
        }
    }
    if (xTaskCreatePinnedToCore(qr_task, "tab5_qr", 24576, NULL, 5, &s_task, 1) != pdPASS) {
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
    if (s_decode_task) {
        xTaskNotifyGive(s_decode_task);
    }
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
