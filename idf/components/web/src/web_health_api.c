#include <stdio.h>
#include <string.h>

#include "core/diag.h"
#include "core/health.h"
#include "core/sbuf.h"
#include "core/util.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "web_internal.h"

/* 稳定性仪表：一次只读快照，任务数组由 health_task_snapshot 临时分配后释放。 */
esp_err_t handler_health(httpd_req_t *req)
{
    if (!web_require_auth(req)) {
        return ESP_OK;
    }
    esp_reset_reason_t reason = esp_reset_reason();
    int64_t uptime_s = esp_timer_get_time() / 1000000;

    sbuf_t out;
    sbuf_init(&out);
    sbuf_printf(&out, "{\"success\":true,\"uptime_s\":%lld,\"reset_reason\":\"",
                (long long)uptime_s);
    util_json_escape(&out, health_reset_reason_text(reason));
    sbuf_printf(&out, "\",\"reset_code\":%d,\"boot_count\":%u,\"version\":\"", (int)reason,
                (unsigned)health_boot_count());
    util_json_escape(&out, health_version());
    sbuf_printf(&out, "\",\"profile\":\"%s\",\"heap_free\":%u,\"heap_min\":%u,"
                      "\"heap_largest\":%u,\"tasks\":{",
                health_profile_name(), (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));

    health_task_t tasks[HEALTH_TASK_MAX];
    int n = health_task_snapshot(tasks, HEALTH_TASK_MAX);
    for (int i = 0; i < n; i++) {
        sbuf_printf(&out, "%s\"%s\":%u", i ? "," : "", tasks[i].name,
                    (unsigned)tasks[i].high_water_words);
    }
    sbuf_append(&out, "}}");

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send(req, sbuf_cstr(&out), out.len);
    sbuf_free(&out);
    return ESP_OK;
}

/* ---- 持久化事件日志查询（NVS 环形缓冲，最多 32 条） ---- */

typedef struct {
    httpd_req_t *req;
    char buf[512];
    size_t len;
    bool failed;
} diag_chunk_t;

static void diag_flush(diag_chunk_t *c)
{
    if (!c->failed && c->len > 0) {
        if (httpd_resp_send_chunk(c->req, c->buf, c->len) != ESP_OK) {
            c->failed = true;
        }
    }
    c->len = 0;
}

static void diag_write(diag_chunk_t *c, const char *s, size_t n)
{
    while (n > 0 && !c->failed) {
        size_t room = sizeof(c->buf) - c->len;
        if (room == 0) {
            diag_flush(c);
            room = sizeof(c->buf);
        }
        size_t take = n < room ? n : room;
        memcpy(c->buf + c->len, s, take);
        c->len += take;
        s += take;
        n -= take;
    }
}

static void diag_putc(diag_chunk_t *c, char ch)
{
    diag_write(c, &ch, 1);
}

static void diag_put_json_string(diag_chunk_t *c, const char *s)
{
    diag_putc(c, '"');
    for (const char *p = s; *p && !c->failed; p++) {
        unsigned char ch = (unsigned char)*p;
        switch (ch) {
        case '"': diag_write(c, "\\\"", 2); break;
        case '\\': diag_write(c, "\\\\", 2); break;
        case '\n': diag_write(c, "\\n", 2); break;
        case '\r': diag_write(c, "\\r", 2); break;
        case '\t': diag_write(c, "\\t", 2); break;
        default:
            if (ch < 0x20) {
                char tmp[8];
                int n = snprintf(tmp, sizeof(tmp), "\\u%04x", ch);
                if (n > 0) {
                    diag_write(c, tmp, (size_t)n);
                }
            } else {
                diag_putc(c, (char)ch);
            }
        }
    }
    diag_putc(c, '"');
}

/* GET /diag：与 /health 相同的 Basic 认证；分块输出，避免在栈上拼整段 JSON */
esp_err_t handler_diag(httpd_req_t *req)
{
    if (!web_require_auth(req)) {
        return ESP_OK;
    }
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store, must-revalidate");

    diag_chunk_t c;
    c.req = req;
    c.len = 0;
    c.failed = false;

    int count = diag_event_count();
    int cap = diag_capacity();
    char head[96];
    int hn = snprintf(head, sizeof(head),
                      "{\"success\":true,\"capacity\":%d,\"count\":%d,\"events\":[", cap, count);
    if (hn > 0) {
        diag_write(&c, head, (size_t)hn);
    }
    for (int i = 0; i < count && !c.failed; i++) {
        char line[DIAG_LINE_MAX];
        if (!diag_copy_line(i, line, sizeof(line))) {
            continue;
        }
        if (i > 0) {
            diag_putc(&c, ',');
        }
        diag_put_json_string(&c, line);
    }
    diag_write(&c, "]}", 2);
    if (c.failed) {
        return ESP_OK; /* 客户端提前断开，响应已作废 */
    }
    diag_flush(&c);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}
