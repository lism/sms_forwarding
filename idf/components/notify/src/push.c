#include "notify/push.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "core/config.h"
#include "core/diag.h"
#include "core/log.h"
#include "core/sbuf.h"
#include "core/util.h"
#include "esp_crt_bundle.h"
#include "esp_err.h"
#include "esp_http_client.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "nvs.h"

/* 即时重试：只做少量几次快速重试（1s、2s），避免长时间占住串行的 notify 任务；
 * 仍失败则进入持久化待发队列，由 notify 空闲循环按退避计划继续重试。 */
#define PUSH_IMMEDIATE_ATTEMPTS 3
#define PUSH_RETRY_BACKOFF_BASE_MS 1000

/* 待发队列：NVS 持久化，掉电/重启不丢；容量与单条字段上限受 NVS 24KB 约束 */
#define PUSH_PENDING_MAX 8
#define PUSH_PENDING_NS "sms_pushq"
#define PUSH_PENDING_MAGIC 0x50555131u /* "PQU1" */
#define PUSH_PENDING_VERSION 1
#define PUSH_PENDING_NAME_MAX 24
#define PUSH_PENDING_TITLE_MAX 96
#define PUSH_PENDING_TIME_MAX 24
#define PUSH_PENDING_MSG_MAX 512
#define PUSH_PENDING_MAX_ATTEMPTS 40
#define PUSH_PENDING_TTL_S (24 * 3600)
#define PUSH_PENDING_FIRST_DELAY_MS 15000
#define PUSH_PENDING_BACKOFF_MIN_MS 15000
#define PUSH_PENDING_BACKOFF_MAX_MS 300000

typedef struct {
    uint32_t magic;
    uint8_t version;
    uint8_t kind;
    uint8_t channel_index;
    int8_t slot;
    uint8_t reserved[3];
    uint32_t created_epoch;    /* 入队时的墙上时间；NTP 未同步为 0 */
    uint32_t created_uptime_s; /* 入队时的 uptime 秒，无网络时间时用于 24h 过期判断 */
    char channel_name[PUSH_PENDING_NAME_MAX];
    char title[PUSH_PENDING_TITLE_MAX];
    char timestamp[PUSH_PENDING_TIME_MAX];
    char message[PUSH_PENDING_MSG_MAX];
} push_pending_t;

typedef struct {
    uint8_t attempts;
    int64_t next_try_us;
} push_pending_rt_t;

static nvs_handle_t s_pending_nvs;
static bool s_pending_ready;
static int s_pending_count;
static volatile bool s_pending_kick;
static push_pending_rt_t s_pending_rt[PUSH_PENDING_MAX];
static SemaphoreHandle_t s_push_io_lock; /* 同一时刻只跑一个 HTTPS 会话，避免堆峰值叠加 */

typedef struct {
    sbuf_t url;
    sbuf_t body;
    const char *content_type;
    bool is_get;
} push_request_t;

static void request_init(push_request_t *req)
{
    sbuf_init(&req->url);
    sbuf_init(&req->body);
    req->content_type = "application/json";
    req->is_get = false;
}

static void request_free(push_request_t *req)
{
    sbuf_free(&req->url);
    sbuf_free(&req->body);
}

/* 判断 JSON 里某个布尔字段是否为 true（容忍 ": true" 这种带空格的写法） */
static bool json_bool_true(const char *resp, const char *key)
{
    size_t klen = strlen(key);
    const char *p = resp;
    while ((p = strstr(p, key)) != NULL) {
        const char *q = p + klen;
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') {
            q++;
        }
        if (*q == ':') {
            q++;
            while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') {
                q++;
            }
            return strncmp(q, "true", 4) == 0;
        }
        p += klen;
    }
    return false;
}

/* 部分平台 HTTP 200 但业务失败，需要检查响应体 */
static bool body_is_success(const push_channel_t *ch, const char *resp)
{
    switch (ch->type) {
    case PUSH_TYPE_DINGTALK:
        return strstr(resp, "\"errcode\":0") != NULL;
    case PUSH_TYPE_FEISHU:
    case PUSH_TYPE_SERVERCHAN:
        return strstr(resp, "\"code\":0") != NULL;
    case PUSH_TYPE_PUSHPLUS:
        return strstr(resp, "\"code\":200") != NULL;
    case PUSH_TYPE_TELEGRAM:
        return json_bool_true(resp, "\"ok\"");
    default:
        return true;
    }
}

typedef struct {
    char buf[512];
    size_t len;
} http_body_t;

/* esp_http_client_perform() 会自己把响应体读掉，不留给 esp_http_client_read_response()。
 * 所以在事件回调里顺手存一份，用来做业务成功判断。 */
static esp_err_t http_on_data(esp_http_client_event_t *evt)
{
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->user_data) {
        http_body_t *body = (http_body_t *)evt->user_data;
        if (evt->data_len > 0 && body->len < sizeof(body->buf) - 1) {
            size_t room = sizeof(body->buf) - 1 - body->len;
            size_t n = (size_t)evt->data_len < room ? (size_t)evt->data_len : room;
            memcpy(body->buf + body->len, evt->data, n);
            body->len += n;
            body->buf[body->len] = '\0';
        }
    }
    return ESP_OK;
}

static void format_net_reason(esp_err_t err, int sock_errno, char *out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    if (err == ESP_ERR_HTTP_EAGAIN || err == ESP_ERR_HTTP_READ_TIMEOUT) {
        snprintf(out, cap, "请求超时");
        return;
    }
#ifdef EAI_FAIL
    if (err == ESP_ERR_HTTP_CONNECT &&
        (sock_errno == EAI_FAIL || sock_errno == EAI_NONAME)) {
        snprintf(out, cap, "DNS解析失败(errno=%d)", sock_errno);
        return;
    }
#endif
    if (err == ESP_ERR_HTTP_CONNECT) {
        snprintf(out, cap, "连接失败(errno=%d)", sock_errno);
        return;
    }
    snprintf(out, cap, "%s(errno=%d)", esp_err_to_name(err), sock_errno);
}

static bool execute_once_inner(const push_channel_t *ch, const push_request_t *req,
                               const char *name, int *status_out, char *reason, size_t reason_cap)
{
    http_body_t acc = {0};
    esp_http_client_config_t cfg = {
        .url = sbuf_cstr(&req->url),
        .timeout_ms = 10000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .event_handler = http_on_data,
        .user_data = &acc,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        log_line("[%s] HTTP 客户端创建失败", name);
        if (reason && reason_cap) {
            snprintf(reason, reason_cap, "HTTP客户端创建失败");
        }
        if (status_out) {
            *status_out = 0;
        }
        return false;
    }

    if (req->is_get) {
        esp_http_client_set_method(client, HTTP_METHOD_GET);
    } else {
        esp_http_client_set_method(client, HTTP_METHOD_POST);
        esp_http_client_set_header(client, "Content-Type", req->content_type);
        esp_http_client_set_post_field(client, sbuf_cstr(&req->body), (int)req->body.len);
    }

    bool ok = false;
    esp_err_t err = esp_http_client_perform(client);
    if (err != ESP_OK) {
        int sock_errno = esp_http_client_get_errno(client);
        log_line("[%s] HTTP 请求失败: %s（errno=%d，可用堆=%u KB）", name, esp_err_to_name(err),
                 sock_errno, (unsigned)(esp_get_free_heap_size() / 1024));
        if (reason && reason_cap) {
            format_net_reason(err, sock_errno, reason, reason_cap);
        }
        *status_out = 0;
        esp_http_client_cleanup(client);
        return false;
    }

    int status = esp_http_client_get_status_code(client);
    *status_out = status;
    log_line("[%s] 响应码: %d", name, status);

    const char *resp = acc.buf;
    if (acc.len > 0) {
        log_line("[%s] 响应: %s", name, resp);
    } else {
        log_line("[%s] 响应体为空", name);
    }

    if (status >= 200 && status < 300) {
        ok = body_is_success(ch, resp);
        if (!ok) {
            log_line("[%s] 平台返回业务失败", name);
            if (reason && reason_cap) {
                snprintf(reason, reason_cap, "业务失败");
            }
        }
    } else if (reason && reason_cap) {
        snprintf(reason, reason_cap, "HTTP %d", status);
    }
    esp_http_client_cleanup(client);

    if (ok) {
        log_line("[%s] 推送成功", name);
    }
    return ok;
}

/* 所有 HTTPS 推送（即时、待发补发、/push_test）共用一把串行锁：
 * 同一时刻只有一个 TLS 会话，避免双卡 profile 堆峰值叠加。 */
static bool execute_once(const push_channel_t *ch, const push_request_t *req,
                         const char *name, int *status_out, char *reason, size_t reason_cap)
{
    bool locked = false;
    if (s_push_io_lock) {
        if (xSemaphoreTake(s_push_io_lock, pdMS_TO_TICKS(30000)) != pdTRUE) {
            log_line("[%s] 等待其它推送会话超时，稍后重试", name);
            if (status_out) {
                *status_out = 0;
            }
            if (reason && reason_cap) {
                snprintf(reason, reason_cap, "等待推送串行锁超时");
            }
            return false;
        }
        locked = true;
    }
    bool ok = execute_once_inner(ch, req, name, status_out, reason, reason_cap);
    if (locked) {
        xSemaphoreGive(s_push_io_lock);
    }
    return ok;
}

/**
 * 统一文案：
 *  - 短信：📱短信通知 / 发送者 / 内容 / 时间
 *  - 系统通知：🔔 标题 / 正文 / 时间
 * JSON 需要字面 \n（两个字符），表单编码需要真实换行，所以准备两份。
 */
static void build_texts(const char *title, const char *message, const char *timestamp,
                        const char *self_phone, push_kind_t kind, sbuf_t *json_safe, sbuf_t *plain)
{
    sbuf_t s_title, s_msg, s_time;
    sbuf_init(&s_title);
    sbuf_init(&s_msg);
    sbuf_init(&s_time);
    util_json_escape(&s_title, title);
    util_json_escape(&s_msg, message);
    util_json_escape(&s_time, timestamp);

    if (kind == PUSH_KIND_CALL) {
        /* 来电通知：message 已是「[标签] 来电：号码（仅通知，不接听）」；按原样显示 */
        sbuf_printf(json_safe, "%s", sbuf_cstr(&s_msg));
        sbuf_printf(plain, "%s", message);
    } else if (kind == PUSH_KIND_NOTICE) {
        sbuf_printf(json_safe, "🔔 %s", sbuf_cstr(&s_title));
        sbuf_printf(plain, "%s", title);
        if (message[0]) {
            sbuf_append(json_safe, "\\n");
            sbuf_printf(json_safe, "%s", sbuf_cstr(&s_msg));
            sbuf_append(plain, "\n");
            sbuf_append(plain, message);
        }
    } else {
        sbuf_printf(json_safe, "📱短信通知\\n发送者: %s\\n内容: %s", sbuf_cstr(&s_title),
                    sbuf_cstr(&s_msg));
        sbuf_printf(plain, "发送者: %s\n内容: %s", title, message);
    }
    if (timestamp[0]) {
        sbuf_append(json_safe, "\\n时间: ");
        sbuf_printf(json_safe, "%s", sbuf_cstr(&s_time));
        sbuf_printf(plain, "\n时间: %s", timestamp);
    }

    /* 本机号码（SIM 卡号码）统一追加在末尾，所有文本型通道自动带上 */
    if (self_phone && self_phone[0]) {
        sbuf_t s_phone;
        sbuf_init(&s_phone);
        util_json_escape(&s_phone, self_phone);
        sbuf_printf(json_safe, "\\n本机号码: %s", sbuf_cstr(&s_phone));
        sbuf_printf(plain, "\n本机号码: %s", self_phone);
        sbuf_free(&s_phone);
    }

    sbuf_free(&s_title);
    sbuf_free(&s_msg);
    sbuf_free(&s_time);
}

static void build_request(const push_channel_t *ch, int slot, const char *title,
                          const char *message, const char *timestamp, push_kind_t kind,
                          push_request_t *req)
{
    request_init(req);

    sbuf_t s_title, s_msg, s_time, s_phone, s_sim_label, content, plain;
    sbuf_init(&s_title);
    sbuf_init(&s_msg);
    sbuf_init(&s_time);
    sbuf_init(&s_phone);
    sbuf_init(&s_sim_label);
    sbuf_init(&content);
    sbuf_init(&plain);
    util_json_escape(&s_title, title ? title : "");
    util_json_escape(&s_msg, message ? message : "");
    util_json_escape(&s_time, timestamp ? timestamp : "");

    /* 本机号码/来源卡：按 slot 取每卡配置（用户手填或启动时自动获取）；
     * 系统通知（slot<0）没有来源卡，沿用全局镜像，{sim_slot} 留空。 */
    char self_phone[sizeof(((app_config_t *)0)->self_phone)];
    char sim_slot[8] = {0};
    char sim_label[sizeof(((modem_cfg_t *)0)->label)] = {0};
    app_config_t *cfg = config_lock();
    const modem_cfg_t *m = config_modem(slot);
    if (m) {
        snprintf(self_phone, sizeof(self_phone), "%s", m->self_phone);
        config_modem_label(slot, sim_label, sizeof(sim_label));
        snprintf(sim_slot, sizeof(sim_slot), "%d", slot + 1);
    } else {
        snprintf(self_phone, sizeof(self_phone), "%s", cfg->self_phone);
    }
    config_unlock();
    util_json_escape(&s_phone, self_phone);
    util_json_escape(&s_sim_label, sim_label);

    build_texts(title ? title : "", message ? message : "", timestamp ? timestamp : "", self_phone,
                kind, &content, &plain);

    switch (ch->type) {
    case PUSH_TYPE_POST_JSON:
        sbuf_printf(&req->url, "%s", ch->url);
        sbuf_printf(&req->body,
                    "{\"sender\":\"%s\",\"message\":\"%s\",\"timestamp\":\"%s\","
                    "\"self_phone\":\"%s\"}",
                    sbuf_cstr(&s_title), sbuf_cstr(&s_msg), sbuf_cstr(&s_time),
                    sbuf_cstr(&s_phone));
        break;

    case PUSH_TYPE_BARK:
        sbuf_printf(&req->url, "%s", ch->url);
        sbuf_printf(&req->body, "{\"title\":\"%s\",\"body\":\"%s", sbuf_cstr(&s_title),
                    sbuf_cstr(&s_msg));
        if (self_phone[0]) {
            sbuf_printf(&req->body, "\\n本机号码: %s", sbuf_cstr(&s_phone));
        }
        sbuf_append(&req->body, "\"}");
        break;

    case PUSH_TYPE_GET:
        sbuf_printf(&req->url, "%s%c", ch->url, strchr(ch->url, '?') ? '&' : '?');
        sbuf_append(&req->url, "sender=");
        util_url_encode(&req->url, title ? title : "");
        sbuf_append(&req->url, "&message=");
        util_url_encode(&req->url, message ? message : "");
        sbuf_append(&req->url, "&timestamp=");
        util_url_encode(&req->url, timestamp ? timestamp : "");
        sbuf_append(&req->url, "&self_phone=");
        util_url_encode(&req->url, self_phone);
        req->is_get = true;
        break;

    case PUSH_TYPE_DINGTALK: {
        sbuf_append(&req->url, ch->url);
        if (ch->key1[0]) {
            int64_t ts = util_utc_ms();
            sbuf_t sign_to_sign, sign;
            sbuf_init(&sign_to_sign);
            sbuf_init(&sign);
            sbuf_printf(&sign_to_sign, "%lld\n%s", (long long)ts, ch->key1);
            util_hmac_sha256_b64(&sign, ch->key1, sbuf_cstr(&sign_to_sign));
            sbuf_append(&req->url, strchr(ch->url, '?') ? "&" : "?");
            sbuf_printf(&req->url, "timestamp=%lld&sign=", (long long)ts);
            util_url_encode(&req->url, sbuf_cstr(&sign));
            sbuf_free(&sign_to_sign);
            sbuf_free(&sign);
        }
        sbuf_printf(&req->body, "{\"msgtype\":\"text\",\"text\":{\"content\":\"%s\"}}",
                    sbuf_cstr(&content));
        break;
    }

    case PUSH_TYPE_PUSHPLUS: {
        sbuf_printf(&req->url, "%s", ch->url[0] ? ch->url : "http://www.pushplus.plus/send");
        const char *channel = "wechat";
        if (ch->key2[0] && (strcmp(ch->key2, "wechat") == 0 ||
                            strcmp(ch->key2, "extension") == 0 ||
                            strcmp(ch->key2, "app") == 0)) {
            channel = ch->key2;
        }
        sbuf_printf(&req->body,
                    "{\"token\":\"%s\",\"title\":\"%s\",\"content\":\"%s\",\"channel\":\"%s\"}",
                    ch->key1, sbuf_cstr(&s_title), sbuf_cstr(&content), channel);
        break;
    }

    case PUSH_TYPE_SERVERCHAN: {
        if (ch->url[0]) {
            sbuf_printf(&req->url, "%s", ch->url);
        } else {
            sbuf_printf(&req->url, "https://sctapi.ftqq.com/%s.send", ch->key1);
        }
        req->content_type = "application/x-www-form-urlencoded";
        sbuf_append(&req->body, "title=");
        util_url_encode(&req->body, title ? title : "");
        sbuf_append(&req->body, "&desp=");
        util_url_encode(&req->body, sbuf_cstr(&plain));
        break;
    }

    case PUSH_TYPE_CUSTOM: {
        sbuf_printf(&req->url, "%s", ch->url);
        const char *p = ch->custom_body;
        while (*p) {
            if (strncmp(p, "{sender}", 8) == 0) {
                sbuf_append(&req->body, sbuf_cstr(&s_title));
                p += 8;
            } else if (strncmp(p, "{message}", 9) == 0) {
                sbuf_append(&req->body, sbuf_cstr(&s_msg));
                p += 9;
            } else if (strncmp(p, "{timestamp}", 11) == 0) {
                sbuf_append(&req->body, sbuf_cstr(&s_time));
                p += 11;
            } else if (strncmp(p, "{self_phone}", 12) == 0) {
                sbuf_append(&req->body, sbuf_cstr(&s_phone));
                p += 12;
            } else if (strncmp(p, "{sim_label}", 11) == 0) {
                sbuf_append(&req->body, sbuf_cstr(&s_sim_label));
                p += 11;
            } else if (strncmp(p, "{sim_slot}", 10) == 0) {
                sbuf_append(&req->body, sim_slot);
                p += 10;
            } else {
                sbuf_append_char(&req->body, *p++);
            }
        }
        break;
    }

    case PUSH_TYPE_FEISHU: {
        sbuf_append(&req->body, "{");
        if (ch->key1[0]) {
            time_t ts = time(NULL);
            sbuf_t to_sign, sign;
            sbuf_init(&to_sign);
            sbuf_init(&sign);
            sbuf_printf(&to_sign, "%lld\n%s", (long long)ts, ch->key1);
            util_hmac_sha256_b64(&sign, sbuf_cstr(&to_sign), "");
            sbuf_printf(&req->body, "\"timestamp\":\"%lld\",\"sign\":\"%s\",", (long long)ts,
                        sbuf_cstr(&sign));
            sbuf_free(&to_sign);
            sbuf_free(&sign);
        }
        sbuf_printf(&req->body, "\"msg_type\":\"text\",\"content\":{\"text\":\"%s\"}}",
                    sbuf_cstr(&content));
        sbuf_printf(&req->url, "%s", ch->url);
        break;
    }

    case PUSH_TYPE_GOTIFY: {
        sbuf_append(&req->url, ch->url);
        if (ch->url[strlen(ch->url) - 1] != '/') {
            sbuf_append_char(&req->url, '/');
        }
        sbuf_printf(&req->url, "message?token=%s", ch->key1);
        sbuf_printf(&req->body, "{\"title\":\"%s\",\"message\":\"%s\",\"priority\":5}",
                    sbuf_cstr(&s_title), sbuf_cstr(&content));
        break;
    }

    case PUSH_TYPE_TELEGRAM: {
        sbuf_append(&req->url, ch->url[0] ? ch->url : "https://api.telegram.org");
        while (req->url.len > 0 && req->url.data[req->url.len - 1] == '/') {
            req->url.data[--req->url.len] = '\0';
        }
        sbuf_printf(&req->url, "/bot%s/sendMessage", ch->key2);
        sbuf_printf(&req->body, "{\"chat_id\":\"%s\",\"text\":\"%s\"}", ch->key1,
                    sbuf_cstr(&content));
        break;
    }

    default:
        log_line("[%s] 未知推送类型 %d", ch->name, ch->type);
        break;
    }

    sbuf_free(&s_title);
    sbuf_free(&s_msg);
    sbuf_free(&s_time);
    sbuf_free(&s_phone);
    sbuf_free(&s_sim_label);
    sbuf_free(&content);
    sbuf_free(&plain);
}

typedef enum {
    PUSH_SEND_OK = 0,
    PUSH_SEND_RETRYABLE_FAIL, /* 网络类失败（status=0/5xx/429），可进入待发队列 */
    PUSH_SEND_FINAL_FAIL,     /* 4xx、2xx 业务失败、配置错误等，不再重试/入队 */
} push_send_outcome_t;

static push_send_outcome_t push_send_channel_ex(const push_channel_t *channel, int slot,
                                                const char *title, const char *message,
                                                const char *timestamp, push_kind_t kind)
{
    if (!channel->enabled) {
        return PUSH_SEND_FINAL_FAIL;
    }
    const char *name = channel->name[0] ? channel->name : "通道";

    push_request_t req;
    build_request(channel, slot, title, message, timestamp, kind, &req);
    if (req.url.len == 0) {
        log_line("[%s] 推送 URL 为空，跳过", name);
        diag_event("推送[%.20s] URL为空，跳过", name);
        request_free(&req);
        return PUSH_SEND_FINAL_FAIL;
    }
    log_line("发送到推送通道: %s", name);

    int last_status = 0;
    char last_reason[48] = {0};
    for (int attempt = 1; attempt <= PUSH_IMMEDIATE_ATTEMPTS; attempt++) {
        if (attempt > 1) {
            const uint32_t delay =
                (uint32_t)PUSH_RETRY_BACKOFF_BASE_MS << (attempt - 2);
            vTaskDelay(pdMS_TO_TICKS(delay));
            log_line("[%s] 重试 (%d/%d)...", name, attempt, PUSH_IMMEDIATE_ATTEMPTS);
        }
        int status = 0;
        char reason[48] = {0};
        if (execute_once(channel, &req, name, &status, reason, sizeof(reason))) {
            request_free(&req);
            diag_event("推送[%.20s] 成功", name);
            return PUSH_SEND_OK;
        }
        last_status = status;
        snprintf(last_reason, sizeof(last_reason), "%s", reason);
        /* 只有"可能没送到"的情况才重试：网络错误（status==0）、5xx、429。
         * 2xx 说明平台已经收到并给出应答，即使业务字段判失败，重试也只会让用户收到重复通知。 */
        const bool retryable = (status == 0) || status >= 500 || status == 429;
        if (!retryable) {
            if (status >= 200 && status < 300) {
                log_line("[%s] 请求已送达（HTTP %d），不再重试", name, status);
                diag_event("推送[%.20s] 业务失败 HTTP%d", name, status);
            } else {
                log_line("[%s] 客户端错误 %d，跳过重试", name, status);
                diag_event("推送[%.20s] 客户端错误 HTTP%d", name, status);
            }
            request_free(&req);
            return PUSH_SEND_FINAL_FAIL;
        }
    }

    request_free(&req);
    log_line("[%s] 多次重试后仍失败", name);
    if (last_status == 0) {
        diag_event("推送[%.20s] 失败 %s", name, last_reason[0] ? last_reason : "网络错误");
    } else {
        diag_event("推送[%.20s] 失败 HTTP%d", name, last_status);
    }
    return PUSH_SEND_RETRYABLE_FAIL;
}

bool push_send_channel(const push_channel_t *channel, int slot, const char *title,
                       const char *message, const char *timestamp, push_kind_t kind)
{
    return push_send_channel_ex(channel, slot, title, message, timestamp, kind) == PUSH_SEND_OK;
}

bool push_channel_needs_time(const push_channel_t *channel)
{
    if (!channel) {
        return false;
    }
    /* 只有配了加签密钥的钉钉/飞书用当前时间算签名；普通 webhook 发什么时间都收 */
    return channel->key1[0] != '\0' &&
           (channel->type == PUSH_TYPE_DINGTALK || channel->type == PUSH_TYPE_FEISHU);
}

/* ---- 持久化待发队列 ---- */

static void copy_utf8(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) {
            n--;
        }
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static int64_t pending_age_s(const push_pending_t *e)
{
    time_t now = time(NULL);
    if (e->created_epoch >= 1700000000u && (uint32_t)now >= 1700000000u) {
        return (int64_t)(uint32_t)now - (int64_t)e->created_epoch;
    }
    int64_t up_s = esp_timer_get_time() / 1000000;
    if (e->created_uptime_s > 0 && up_s >= (int64_t)e->created_uptime_s) {
        return up_s - (int64_t)e->created_uptime_s;
    }
    return 0; /* 无法判断时间跨度时由最大重试次数兜底 */
}

static bool pending_load_entry(int index, push_pending_t *out)
{
    if (!s_pending_ready || index < 0 || index >= s_pending_count) {
        return false;
    }
    char key[8];
    snprintf(key, sizeof(key), "q%d", index);
    size_t len = sizeof(*out);
    esp_err_t err = nvs_get_blob(s_pending_nvs, key, out, &len);
    return err == ESP_OK && len == sizeof(*out) && out->magic == PUSH_PENDING_MAGIC &&
           out->version == PUSH_PENDING_VERSION;
}

static void pending_remove(int index)
{
    if (index < 0 || index >= s_pending_count) {
        return;
    }
    push_pending_t *tmp = malloc(sizeof(*tmp));
    esp_err_t err = ESP_OK;
    if (!tmp) {
        log_line("待发队列：内存不足，无法整理第 %d 条", index + 1);
    } else {
        for (int i = index; i < s_pending_count - 1; i++) {
            char kf[8], kt[8];
            snprintf(kf, sizeof(kf), "q%d", i + 1);
            snprintf(kt, sizeof(kt), "q%d", i);
            size_t len = sizeof(*tmp);
            err = nvs_get_blob(s_pending_nvs, kf, tmp, &len);
            if (err == ESP_OK && len == sizeof(*tmp) && tmp->magic == PUSH_PENDING_MAGIC) {
                err = nvs_set_blob(s_pending_nvs, kt, tmp, sizeof(*tmp));
            } else if (err == ESP_OK) {
                err = ESP_ERR_INVALID_SIZE;
            }
            if (err != ESP_OK) {
                break;
            }
        }
        if (err == ESP_OK) {
            char kl[8];
            snprintf(kl, sizeof(kl), "q%d", s_pending_count - 1);
            (void)nvs_erase_key(s_pending_nvs, kl);
        }
        free(tmp);
    }
    for (int i = index; i < s_pending_count - 1; i++) {
        s_pending_rt[i] = s_pending_rt[i + 1];
    }
    s_pending_count--;
    memset(&s_pending_rt[s_pending_count], 0, sizeof(s_pending_rt[0]));
    if (err != ESP_OK) {
        log_line("待发队列整理 NVS 失败: %s", esp_err_to_name(err));
    }
    if (nvs_set_u8(s_pending_nvs, "cnt", (uint8_t)s_pending_count) == ESP_OK) {
        nvs_commit(s_pending_nvs);
    }
}

static bool pending_add(const push_channel_t *ch, int channel_index, int slot, const char *title,
                        const char *message, const char *timestamp, push_kind_t kind)
{
    const char *name = (ch && ch->name[0]) ? ch->name : "通道";
    if (!s_pending_ready) {
        log_line("[%s] 待发队列不可用，失败通知无法持久化", name);
        return false;
    }

    push_pending_t *e = calloc(1, sizeof(*e));
    if (!e) {
        log_line("[%s] 内存不足，无法保存待发通知", name);
        diag_event("推送[%.20s] 进入待发队列失败: 内存不足", name);
        return false;
    }
    e->magic = PUSH_PENDING_MAGIC;
    e->version = PUSH_PENDING_VERSION;
    e->kind = (uint8_t)kind;
    e->channel_index = (uint8_t)(channel_index < 0 ? 0 : (channel_index > 255 ? 255 : channel_index));
    e->slot = (int8_t)slot;
    time_t now = time(NULL);
    e->created_epoch = ((uint32_t)now >= 1700000000u) ? (uint32_t)now : 0;
    e->created_uptime_s = (uint32_t)(esp_timer_get_time() / 1000000);
    copy_utf8(e->channel_name, sizeof(e->channel_name), name);
    copy_utf8(e->title, sizeof(e->title), title ? title : "");
    copy_utf8(e->message, sizeof(e->message), message ? message : "");
    copy_utf8(e->timestamp, sizeof(e->timestamp), timestamp ? timestamp : "");

    bool dropped_oldest = false;
    esp_err_t err = ESP_OK;
    int index;
    if (s_pending_count < PUSH_PENDING_MAX) {
        index = s_pending_count;
    } else {
        /* 满了：丢最旧（q0），其余整体前移一位 */
        dropped_oldest = true;
        index = PUSH_PENDING_MAX - 1;
        push_pending_t *tmp = malloc(sizeof(*tmp));
        if (!tmp) {
            log_line("待发队列已满且内存不足，丢弃本次待发通知 [%s]", name);
            diag_event("待发队列已满，丢弃通知[%.20s]", name);
            free(e);
            return false;
        }
        for (int i = 0; i < PUSH_PENDING_MAX - 1; i++) {
            char kf[8], kt[8];
            snprintf(kf, sizeof(kf), "q%d", i + 1);
            snprintf(kt, sizeof(kt), "q%d", i);
            size_t len = sizeof(*tmp);
            err = nvs_get_blob(s_pending_nvs, kf, tmp, &len);
            if (err == ESP_OK && len == sizeof(*tmp) && tmp->magic == PUSH_PENDING_MAGIC) {
                err = nvs_set_blob(s_pending_nvs, kt, tmp, sizeof(*tmp));
            } else if (err == ESP_OK) {
                err = ESP_ERR_INVALID_SIZE;
            }
            if (err != ESP_OK) {
                break;
            }
        }
        free(tmp);
        if (err != ESP_OK) {
            log_line("待发队列已满，整理旧条目失败: %s；丢弃本次通知 [%s]", esp_err_to_name(err),
                     name);
            diag_event("待发队列已满，入队失败[%.20s]", name);
            free(e);
            return false;
        }
        log_line("待发队列已满（%d 条），丢弃最旧通知，本次 [%s] 仍入队", PUSH_PENDING_MAX, name);
        diag_event("待发队列已满，丢弃最旧通知");
    }

    char key[8];
    snprintf(key, sizeof(key), "q%d", index);
    err = nvs_set_blob(s_pending_nvs, key, e, sizeof(*e));
    if (err == ESP_OK) {
        err = nvs_set_u8(s_pending_nvs, "cnt",
                         (uint8_t)(dropped_oldest ? PUSH_PENDING_MAX : s_pending_count + 1));
    }
    if (err == ESP_OK) {
        err = nvs_commit(s_pending_nvs);
    }
    if (err != ESP_OK) {
        log_line("[%s] 待发队列写入 NVS 失败: %s", name, esp_err_to_name(err));
        diag_event("推送[%.20s] 入队失败: NVS 错误", name);
        free(e);
        return false;
    }

    if (dropped_oldest) {
        for (int i = 0; i < PUSH_PENDING_MAX - 1; i++) {
            s_pending_rt[i] = s_pending_rt[i + 1];
        }
    } else {
        s_pending_count++;
    }
    s_pending_rt[index].attempts = 0;
    s_pending_rt[index].next_try_us =
        esp_timer_get_time() + (int64_t)PUSH_PENDING_FIRST_DELAY_MS * 1000;

    log_line("[%s] 通知进入待发队列（%d/%d 条）", name, s_pending_count, PUSH_PENDING_MAX);
    diag_event("推送[%.20s] 进入待发队列（%d/%d）", name, s_pending_count, PUSH_PENDING_MAX);
    free(e);
    return true;
}

void push_pending_init(void)
{
    if (!s_push_io_lock) {
        s_push_io_lock = xSemaphoreCreateMutex();
        if (!s_push_io_lock) {
            log_line("推送串行锁创建失败，TLS 会话可能并发");
        }
    }
    if (s_pending_ready) {
        return;
    }

    esp_err_t err = nvs_open(PUSH_PENDING_NS, NVS_READWRITE, &s_pending_nvs);
    if (err != ESP_OK) {
        log_line("推送待发队列：NVS 打开失败: %s（失败通知不持久化，降级为仅日志）",
                 esp_err_to_name(err));
        return;
    }

    uint8_t cnt = 0;
    if (nvs_get_u8(s_pending_nvs, "cnt", &cnt) != ESP_OK) {
        cnt = 0;
    }
    if (cnt > PUSH_PENDING_MAX) {
        cnt = PUSH_PENDING_MAX;
    }
    int loaded = 0;
    push_pending_t *tmp = malloc(sizeof(*tmp));
    if (tmp) {
        for (int i = 0; i < cnt; i++) {
            char key[8];
            snprintf(key, sizeof(key), "q%d", i);
            size_t len = sizeof(*tmp);
            esp_err_t e = nvs_get_blob(s_pending_nvs, key, tmp, &len);
            if (e != ESP_OK || len != sizeof(*tmp) || tmp->magic != PUSH_PENDING_MAGIC ||
                tmp->version != PUSH_PENDING_VERSION) {
                break;
            }
            loaded++;
        }
        free(tmp);
    }
    s_pending_count = loaded;
    if ((uint8_t)loaded != cnt) {
        nvs_set_u8(s_pending_nvs, "cnt", (uint8_t)loaded);
        nvs_commit(s_pending_nvs);
    }

    int64_t now = esp_timer_get_time();
    for (int i = 0; i < PUSH_PENDING_MAX; i++) {
        s_pending_rt[i].attempts = 0;
        s_pending_rt[i].next_try_us = now + (int64_t)PUSH_PENDING_FIRST_DELAY_MS * 1000;
    }
    s_pending_kick = false;
    s_pending_ready = true;
    if (loaded > 0) {
        log_line("推送待发队列已加载 %d 条，%d 秒后继续重试", loaded,
                 PUSH_PENDING_FIRST_DELAY_MS / 1000);
        diag_event("待发队列加载 %d 条待重试推送", loaded);
    } else {
        log_line("推送待发队列已就绪");
    }
}

uint32_t push_pending_idle_ms(void)
{
    if (!s_pending_ready || s_pending_count == 0) {
        return 0xFFFFFFFFu;
    }
    if (s_pending_kick) {
        return 0;
    }
    int64_t now = esp_timer_get_time();
    int64_t soonest = INT64_MAX;
    for (int i = 0; i < s_pending_count; i++) {
        if (s_pending_rt[i].next_try_us < soonest) {
            soonest = s_pending_rt[i].next_try_us;
        }
    }
    if (soonest <= now) {
        return 0;
    }
    int64_t wait_ms = (soonest - now + 999) / 1000;
    if (wait_ms > 1000) {
        wait_ms = 1000;
    }
    if (wait_ms < 50) {
        wait_ms = 50;
    }
    return (uint32_t)wait_ms;
}

void push_pending_kick(void)
{
    s_pending_kick = true;
}

void push_pending_retry_step(void)
{
    if (!s_pending_ready || s_pending_count == 0) {
        s_pending_kick = false;
        return;
    }
    int64_t now = esp_timer_get_time();
    if (s_pending_kick) {
        s_pending_kick = false;
        for (int i = 0; i < s_pending_count; i++) {
            s_pending_rt[i].next_try_us = now;
        }
    }
    int idx = -1;
    for (int i = 0; i < s_pending_count; i++) {
        if (s_pending_rt[i].next_try_us <= now) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        return;
    }

    push_pending_t *e = malloc(sizeof(*e));
    if (!e) {
        log_line("待发队列：内存不足，跳过本轮重试");
        return;
    }
    if (!pending_load_entry(idx, e)) {
        log_line("待发队列第 %d 条读取失败，已移除", idx + 1);
        diag_event("待发队列第 %d 条损坏，已移除", idx + 1);
        free(e);
        pending_remove(idx);
        return;
    }

    char name[PUSH_PENDING_NAME_MAX];
    snprintf(name, sizeof(name), "%s", e->channel_name[0] ? e->channel_name : "通道");
    int64_t age = pending_age_s(e);
    if (age > PUSH_PENDING_TTL_S) {
        log_line("待发队列：[%s] 已保存超过 24 小时（%lld 小时），放弃补发", name,
                 (long long)(age / 3600));
        diag_event("待发队列[%.20s] 超过24小时放弃", name);
        free(e);
        pending_remove(idx);
        return;
    }
    if (s_pending_rt[idx].attempts >= PUSH_PENDING_MAX_ATTEMPTS) {
        log_line("待发队列：[%s] 已重试 %u 次仍未成功，放弃补发", name,
                 (unsigned)s_pending_rt[idx].attempts);
        diag_event("待发队列[%.20s] 重试%u次放弃", name,
                   (unsigned)s_pending_rt[idx].attempts);
        free(e);
        pending_remove(idx);
        return;
    }

    /* 用当前配置的对应通道重发：通道被删除/禁用/替换则放弃该项（用日志说明） */
    push_channel_t *ch = malloc(sizeof(*ch));
    if (!ch) {
        log_line("待发队列：内存不足，稍后重试");
        free(e);
        return;
    }
    bool found = false;
    app_config_t *cfg = config_lock();
    if ((int)e->channel_index < cfg->channel_count) {
        const push_channel_t *cur = &cfg->channels[e->channel_index];
        if (config_push_channel_valid(cur) && strcmp(cur->name, e->channel_name) == 0) {
            *ch = *cur;
            found = true;
        }
    }
    config_unlock();
    if (!found) {
        log_line("待发队列：[%s] 通道已删除或禁用，跳过并放弃该待发项", name);
        diag_event("待发队列[%.20s] 通道已删除/禁用，放弃", name);
        free(ch);
        free(e);
        pending_remove(idx);
        return;
    }

    push_request_t req;
    build_request(ch, e->slot, e->title, e->message, e->timestamp, (push_kind_t)e->kind, &req);
    if (req.url.len == 0) {
        request_free(&req);
        log_line("待发队列：[%s] 推送 URL 为空，放弃补发", name);
        diag_event("待发队列[%.20s] URL为空，放弃", name);
        free(ch);
        free(e);
        pending_remove(idx);
        return;
    }

    char reason[48] = {0};
    int status = 0;
    log_line("待发队列：重试 [%s]（第 %u 次）...", name,
             (unsigned)(s_pending_rt[idx].attempts + 1));
    bool ok = execute_once(ch, &req, name, &status, reason, sizeof(reason));
    request_free(&req);
    free(ch);

    if (ok) {
        log_line("待发队列：[%s] 补发成功", name);
        diag_event("待发队列[%.20s] 补发成功", name);
        free(e);
        pending_remove(idx);
        return;
    }

    char fail[64];
    if (status == 0) {
        snprintf(fail, sizeof(fail), "%s", reason[0] ? reason : "网络错误");
    } else {
        snprintf(fail, sizeof(fail), "HTTP %d", status);
    }
    const bool retryable = (status == 0) || status >= 500 || status == 429;
    if (!retryable) {
        if (status >= 200 && status < 300) {
            log_line("待发队列：[%s] 补发已送达但业务失败（%s），不再重试", name, fail);
            diag_event("待发队列[%.20s] 业务失败放弃", name);
        } else {
            log_line("待发队列：[%s] 补发失败（%s，不可重试），放弃", name, fail);
            diag_event("待发队列[%.20s] 放弃 %s", name, fail);
        }
        free(e);
        pending_remove(idx);
        return;
    }

    s_pending_rt[idx].attempts++;
    if (s_pending_rt[idx].attempts >= PUSH_PENDING_MAX_ATTEMPTS) {
        log_line("待发队列：[%s] 补发失败（%s），已重试 %u 次达上限，放弃", name, fail,
                 (unsigned)s_pending_rt[idx].attempts);
        diag_event("待发队列[%.20s] 重试%u次放弃", name,
                   (unsigned)s_pending_rt[idx].attempts);
        free(e);
        pending_remove(idx);
        return;
    }
    uint32_t delay = PUSH_PENDING_BACKOFF_MIN_MS;
    for (uint8_t a = 1; a < s_pending_rt[idx].attempts && delay < PUSH_PENDING_BACKOFF_MAX_MS; a++) {
        delay *= 2;
        if (delay > PUSH_PENDING_BACKOFF_MAX_MS) {
            delay = PUSH_PENDING_BACKOFF_MAX_MS;
        }
    }
    s_pending_rt[idx].next_try_us = esp_timer_get_time() + (int64_t)delay * 1000;
    log_line("待发队列：[%s] 补发失败（%s），%u 秒后重试（第 %u/%u 次）", name, fail,
             (unsigned)(delay / 1000), (unsigned)s_pending_rt[idx].attempts,
             (unsigned)PUSH_PENDING_MAX_ATTEMPTS);
    free(e);
}

void push_send_all_filtered(int slot, const char *title, const char *message,
                            const char *timestamp, push_kind_t kind, push_time_filter_t filter)
{
    typedef struct {
        push_channel_t ch;
        int index;
    } push_snap_t;
    app_config_t *cfg = config_lock();
    int total = cfg->channel_count;
    push_snap_t *snap = calloc((size_t)(total > 0 ? total : 1), sizeof(push_snap_t));
    if (!snap) {
        config_unlock();
        log_line("内存不足，跳过推送");
        return;
    }
    int count = 0;
    for (int i = 0; i < total; i++) {
        const push_channel_t *ch = &cfg->channels[i];
        if (!config_push_channel_valid(ch)) {
            continue;
        }
        const bool needs_time = push_channel_needs_time(ch);
        if ((filter == PUSH_FILTER_INDEPENDENT && needs_time) ||
            (filter == PUSH_FILTER_TIME_DEPENDENT && !needs_time)) {
            continue;
        }
        snap[count].ch = *ch;
        snap[count].index = i;
        count++;
    }
    config_unlock();

    if (count == 0) {
        free(snap);
        log_line("没有符合条件的推送通道");
        return;
    }

    const char *kind_name = kind == PUSH_KIND_CALL ? "来电通知"
                            : (kind == PUSH_KIND_NOTICE ? "系统通知" : "短信");
    log_line("=== 开始多通道推送（%d 个，%s）===", count, kind_name);
    for (int i = 0; i < count; i++) {
        push_send_outcome_t outcome =
            push_send_channel_ex(&snap[i].ch, slot, title, message, timestamp, kind);
        if (outcome == PUSH_SEND_RETRYABLE_FAIL) {
            pending_add(&snap[i].ch, snap[i].index, slot, title, message, timestamp, kind);
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    log_line("=== 多通道推送完成 ===");
    free(snap);
}

void push_send_all(int slot, const char *title, const char *message, const char *timestamp,
                   push_kind_t kind)
{
    push_send_all_filtered(slot, title, message, timestamp, kind, PUSH_FILTER_ALL);
}
