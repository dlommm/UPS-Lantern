#include "app_log.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#define RING_CAP_PSRAM (64 * 1024)
#define RING_CAP_INTERNAL (8 * 1024)
#define LOG_LINE_MAX 256

static char *s_ring;
static size_t s_cap;
static size_t s_head;   // next write offset
static size_t s_total;  // bytes ever written
static SemaphoreHandle_t s_lock;
static vprintf_like_t s_orig_vprintf;

static int log_vprintf(const char *fmt, va_list args)
{
    char line[LOG_LINE_MAX];
    va_list copy;
    va_copy(copy, args);
    int n = vsnprintf(line, sizeof(line), fmt, copy);
    va_end(copy);

    if (n > 0 && s_ring && s_lock &&
        xSemaphoreTake(s_lock, pdMS_TO_TICKS(20)) == pdTRUE) {
        size_t len = n < LOG_LINE_MAX ? (size_t)n : LOG_LINE_MAX - 1;
        for (size_t i = 0; i < len; i++) {
            s_ring[s_head] = line[i];
            s_head = (s_head + 1) % s_cap;
        }
        s_total += len;
        xSemaphoreGive(s_lock);
    }
    // Always forward to the original sink (serial console).
    return s_orig_vprintf ? s_orig_vprintf(fmt, args) : 0;
}

esp_err_t app_log_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;

    s_cap = RING_CAP_PSRAM;
    s_ring = heap_caps_malloc(s_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_ring) {
        s_cap = RING_CAP_INTERNAL;
        s_ring = heap_caps_malloc(s_cap, MALLOC_CAP_8BIT);
    }
    if (!s_ring) return ESP_ERR_NO_MEM;
    memset(s_ring, 0, s_cap);

    s_orig_vprintf = esp_log_set_vprintf(log_vprintf);
    return ESP_OK;
}

size_t app_log_dump(char *out, size_t cap)
{
    if (!s_ring || cap == 0) {
        if (cap) out[0] = '\0';
        return 0;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t avail = s_total < s_cap ? s_total : s_cap;
    size_t want = avail < cap - 1 ? avail : cap - 1;
    // Copy the most recent `want` bytes ending at s_head.
    size_t start = (s_head + s_cap - want) % s_cap;
    for (size_t i = 0; i < want; i++) {
        out[i] = s_ring[(start + i) % s_cap];
    }
    out[want] = '\0';
    xSemaphoreGive(s_lock);
    return want;
}

size_t app_log_total(void)
{
    return s_total;
}
