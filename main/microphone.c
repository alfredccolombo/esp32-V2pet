#include <stdatomic.h>
#include <stdint.h>

#include "bsp/esp-bsp.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "microphone.h"

enum { SAMPLE_RATE = 22050, BLOCK_SAMPLES = SAMPLE_RATE / 50 };

static TaskHandle_t worker;
static atomic_bool requested;
// Negative values distinguish muted, starting, and failed capture.
static atomic_int level = -1;

static void capture(void *arg)
{
    (void)arg;
    esp_codec_dev_handle_t mic = NULL;
    esp_codec_dev_sample_info_t format = {
        .sample_rate = SAMPLE_RATE,
        .channel = 1,
        .bits_per_sample = 16,
    };
    int16_t samples[BLOCK_SAMPLES];

    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (!atomic_load(&requested)) {
            continue;
        }

        if (mic == NULL) {
            mic = bsp_audio_codec_microphone_init();
        }
        int result = mic ? esp_codec_dev_open(mic, &format) : ESP_CODEC_DEV_INVALID_ARG;
        if (result != ESP_CODEC_DEV_OK) {
            ESP_LOGE("microphone", "Codec open failed: %d", result);
            atomic_store(&level, -3);
            continue;
        }
        esp_codec_dev_set_in_gain(mic, 24.0f);
        bool first_block = true;
        int baseline = 0;
        unsigned noise_floor = 100;
        while (atomic_load(&requested)) {
            result = esp_codec_dev_read(mic, samples, sizeof(samples));
            if (result != ESP_CODEC_DEV_OK) {
                ESP_LOGE("microphone", "Capture failed: %d", result);
                atomic_store(&level, -3);
                break;
            }
            if (first_block) {
                ESP_LOGI("microphone", "Capture active");
                first_block = false;
            }
            unsigned peak = 0;
            unsigned energy = 0;
            for (unsigned i = 0; i < BLOCK_SAMPLES; ++i) {
                // Remove DC and reduce slow rumble before estimating sound level.
                int input = samples[i];
                baseline += (input * 256 - baseline) / 48;
                int sample = input - baseline / 256;
                unsigned magnitude = sample < 0 ? -sample : sample;
                energy += magnitude;
                if (magnitude > peak) {
                    peak = magnitude;
                }
            }
            unsigned average = energy / BLOCK_SAMPLES;
            unsigned threshold = noise_floor * 3;
            if (threshold < 220) {
                threshold = 220;
            }
            if (average < threshold) {
                noise_floor = (noise_floor * 31 + average) / 32;
                peak = 0;
            }
            if (atomic_load(&requested)) {
                atomic_store(&level, peak * 100 / 32768);
            }
        }
        esp_codec_dev_close(mic);
        ESP_LOGI("microphone", "Capture closed");
    }
}

bool microphone_init(void)
{
    return xTaskCreate(capture, "microphone", 4096, NULL, 5, &worker) == pdPASS;
}

void microphone_set_enabled(bool enabled)
{
    atomic_store(&requested, enabled);
    atomic_store(&level, enabled ? -2 : -1);
    xTaskNotifyGive(worker);
}

int microphone_level(void)
{
    return atomic_load(&requested) ? atomic_load(&level) : -1;
}
