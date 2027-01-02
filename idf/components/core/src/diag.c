#include "core/diag.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "core/log.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

#define DIAG_NS "sms_diag"
#define DIAG_KEY_SEQ "seq"

static nvs_handle_t s_nvs;
static SemaphoreHandle_t s_mutex;
static bool s_inited;
static bool s_ready;
static uint32_t s_seq; /* 已写入事件总数；环形槽 = (seq-1) % DIAG_CAPACITY */

/* NTP 未同步（时间还停在 1970）时用哪种形式表示时间 */
#define DIAG_EPOCH_VALID_MIN 1700000000u

static size_t format_timestamp(char *out, size_t cap)
{
    time_t now = time(NULL);
    if ((uint32_t)now >= DIAG_EPOCH_VALID_MIN) {
        struct tm tmv;
        if (localtime_r(&now, &tmv)) {
            return (size_t)strftime(out, cap, "%Y%m%d %H:%M:%S ", &tmv);
        }
    }
    int64_t up_s = esp_timer_get_time() / 1000000;
    int n = snprintf(out, cap, "T+%llds ", (long long)up_s);
    if (n < 0) {
        out[0] = '\0';
        return 0;
    }
    if ((size_t)n >= cap) {
        return cap - 1;
    }
    return (size_t)n;
}

/* 单行事件：控制字符替换成空格，避免撑坏 JSON/终端显示 */
static void sanitize_msg(char *s)
{
    for (char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20 && c != 0) {
            *p = ' ';
        }
    }
}

/* 截断到 max 字节，且不切在 UTF-8 多字节字符中间 */
static size_t truncate_utf8(char *s, size_t max)
{
    size_t n = strlen(s);
    if (n <= max) {
        return n;
    }
    n = max;
    while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) {
        n--;
    }
    s[n] = '\0';
    return n;
}

void diag_init(void)
{
    if (s_inited) {
        return;
    }
    s_inited = true;

    s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex) {
        log_line("[DIAG] 事件日志互斥锁创建失败，降级为普通日志");
        return;
    }

    esp_err_t err = nvs_open(DIAG_NS, NVS_READWRITE, &s_nvs);
    if (err != ESP_OK) {
        log_line("[DIAG] 事件日志 NVS 打开失败: %s（降级为普通日志）", esp_err_to_name(err));
        return;
    }

    uint32_t seq = 0;
    if (nvs_get_u32(s_nvs, DIAG_KEY_SEQ, &seq) != ESP_OK) {
        seq = 0;
    }
    s_seq = seq;
    s_ready = true;
}

void diag_event(const char *fmt, ...)
{
    char msg[DIAG_LINE_MAX];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt ? fmt : "", ap);
    va_end(ap);
    sanitize_msg(msg);

    if (!s_ready || !s_mutex) {
        /* 降级：NVS 不可用时至少让串口/Web 日志能看到事件 */
        log_line("[事件] %s", msg);
        return;
    }

    char line[DIAG_LINE_MAX];
    size_t tlen = format_timestamp(line, sizeof(line));
    size_t room = (sizeof(line) - 1 > tlen) ? (sizeof(line) - 1 - tlen) : 0;
    truncate_utf8(msg, room);
    size_t mlen = strlen(msg);
    memcpy(line + tlen, msg, mlen);
    line[tlen + mlen] = '\0';

    if (xSemaphoreTake(s_mutex, portMAX_DELAY) != pdTRUE) {
        log_line("[事件] %s", msg);
        return;
    }

    char key[8];
    uint32_t seq = s_seq;
    int slot = (int)(seq % DIAG_CAPACITY);
    snprintf(key, sizeof(key), "ev%02d", slot);

    esp_err_t err = nvs_set_str(s_nvs, key, line);
    if (err == ESP_OK) {
        err = nvs_set_u32(s_nvs, DIAG_KEY_SEQ, seq + 1);
    }
    if (err == ESP_OK) {
        err = nvs_commit(s_nvs);
    }
    if (err == ESP_OK) {
        s_seq = seq + 1;
    }
    xSemaphoreGive(s_mutex);

    if (err != ESP_OK) {
        log_line("[DIAG] 事件写入 NVS 失败: %s（%s）", esp_err_to_name(err), msg);
    }
}

int diag_event_count(void)
{
    if (!s_ready || !s_mutex) {
        return 0;
    }
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(500)) != pdTRUE) {
        return 0;
    }
    uint32_t seq = s_seq;
    xSemaphoreGive(s_mutex);
    return seq < DIAG_CAPACITY ? (int)seq : DIAG_CAPACITY;
}

int diag_capacity(void)
{
    return DIAG_CAPACITY;
}

bool diag_copy_line(int index, char *out, size_t cap)
{
    if (!out || cap == 0) {
        return false;
    }
    out[0] = '\0';
    if (!s_ready || !s_mutex) {
        return false;
    }
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return false;
    }
    bool ok = false;
    uint32_t seq = s_seq;
    uint32_t total = seq < DIAG_CAPACITY ? seq : DIAG_CAPACITY;
    if (index >= 0 && (uint32_t)index < total) {
        uint32_t oldest = seq >= DIAG_CAPACITY ? seq % DIAG_CAPACITY : 0;
        uint32_t slot = (oldest + (uint32_t)index) % DIAG_CAPACITY;
        char key[8];
        snprintf(key, sizeof(key), "ev%02u", (unsigned)slot);
        size_t len = cap;
        if (nvs_get_str(s_nvs, key, out, &len) == ESP_OK) {
            out[cap - 1] = '\0';
            ok = true;
        }
    }
    xSemaphoreGive(s_mutex);
    return ok;
}
