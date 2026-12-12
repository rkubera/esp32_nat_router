/* Tiny shared beeper for the Tab5 speaker. */
#include "sdkconfig.h"
#include "tab5_beep.h"

#if CONFIG_IDF_TARGET_ESP32P4

#include <math.h>
#include <stdlib.h>
#include "bsp/m5stack_tab5.h"
#include "esp_codec_dev.h"
#include "esp_log.h"
#include "esp_heap_caps.h"

static const char *TAG = "tab5_beep";
static esp_codec_dev_handle_t s_spk;

void tab5_beep_init(void)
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

void tab5_beep(int ms, int freq_hz)
{
    if (s_spk == NULL || ms <= 0) {
        return;
    }
    int samples = 16000 * ms / 1000;
    int16_t *buf = heap_caps_malloc((size_t)samples * 2 * sizeof(int16_t),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        return;
    }
    for (int i = 0; i < samples; i++) {
        int16_t v = (int16_t)(sinf(2.0f * 3.1415926f * freq_hz * i / 16000.0f) * 9000.0f);
        buf[i * 2] = v;
        buf[i * 2 + 1] = v;
    }
    esp_codec_dev_write(s_spk, buf, samples * 2 * sizeof(int16_t));
    free(buf);
}

#else

void tab5_beep_init(void) {}
void tab5_beep(int ms, int freq_hz) { (void)ms; (void)freq_hz; }

#endif
