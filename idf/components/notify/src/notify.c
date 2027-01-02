#include "notify/notify.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "core/config.h"
#include "core/diag.h"
#include "core/log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "notify/email.h"
#include "notify/push.h"
#include "sdkconfig.h"

#define NOTIFY_QUEUE_DEPTH 4
#define NOTIFY_SUBJECT_MAX 200
#define NOTIFY_BODY_MAX 2048
#define NOTIFY_SENDER_MAX 64
#define NOTIFY_TIME_MAX 32
#define NOTIFY_MESSAGE_MAX 1600

typedef struct {
    int slot; /* 短信来源卡；-1=系统通知/邮件 */
    bool do_email;
    bool do_push;
    push_kind_t kind; /* 短信 / 系统通知 / 来电通知（P8） */
    char sender[NOTIFY_SENDER_MAX];
    char timestamp[NOTIFY_TIME_MAX];
    char subject[NOTIFY_SUBJECT_MAX];
    char body[NOTIFY_BODY_MAX];
    char message[NOTIFY_MESSAGE_MAX];
    push_time_filter_t filter; /* 见 push_time_filter_t：只发依赖/不依赖系统时间的通道 */
} notify_job_t;

static QueueHandle_t s_queue;
static volatile int s_pending;

static void notify_worker(void *arg)
{
    (void)arg;
    notify_job_t *job = malloc(sizeof(notify_job_t));
    if (!job) {
        log_line("通知任务内存不足");
        vTaskDelete(NULL);
        return;
    }

    while (1) {
        /* 队列空闲时间顺便驱动持久化待发队列的重试（不另起任务省堆栈，
         * 也天然与邮件/推送串行，TLS 不会并发） */
        uint32_t idle = push_pending_idle_ms();
        TickType_t wait = (idle == 0xFFFFFFFFu) ? portMAX_DELAY : pdMS_TO_TICKS(idle);
        if (xQueueReceive(s_queue, job, wait) != pdTRUE) {
            push_pending_retry_step();
            continue;
        }
        if (job->do_push) {
            push_send_all_filtered(job->slot, job->sender, job->message, job->timestamp,
                                   job->kind, job->filter);
        }
        if (job->do_email) {
            email_send(job->subject, job->body);
        }
        __sync_sub_and_fetch(&s_pending, 1);
    }
}

void notify_init(void)
{
    s_queue = xQueueCreate(NOTIFY_QUEUE_DEPTH, sizeof(notify_job_t));
    if (!s_queue) {
        log_line("通知队列创建失败");
        return;
    }
    push_pending_init();
    xTaskCreate(notify_worker, "notify", 8192, NULL, 3, NULL);
    log_line("通知任务已启动");
}

static void enqueue(notify_job_t *job)
{
    if (!s_queue) {
        return;
    }
    __sync_add_and_fetch(&s_pending, 1);
    if (xQueueSend(s_queue, job, pdMS_TO_TICKS(1000)) != pdTRUE) {
        __sync_sub_and_fetch(&s_pending, 1);
        log_line("通知队列已满，丢弃本次通知");
        diag_event("通知队列已满，丢弃通知（类型=%d）", (int)job->kind);
    } else {
        diag_event("通知已入队（类型=%d 邮件=%d 推送=%d）", (int)job->kind, job->do_email ? 1 : 0,
                   job->do_push ? 1 : 0);
    }
}

/* 双卡 profile：来源卡标签优先用用户配置的名称，为空回退“卡N”。
 * 单卡 profile 不读配置、tag 保持空串，内容与旧版逐字节一致。 */
static void slot_tag(int slot, char *tag, size_t cap)
{
    tag[0] = '\0';
#if CONFIG_SMSF_BOARD_DUAL_ML307A
    if (slot >= 0) {
        char label[sizeof(((modem_cfg_t *)0)->label)];
        config_lock();
        config_modem_label(slot, label, sizeof(label));
        config_unlock();
        if (label[0]) {
            snprintf(tag, cap, "[%s] ", label);
        }
    }
#else
    (void)slot;
    (void)cap;
#endif
}

void notify_sms(int slot, const char *sender, const char *message, const char *timestamp)
{
    app_config_t *cfg = config_lock();
    bool do_email = config_mail_active(cfg);
    bool do_push = false;
    for (int i = 0; i < cfg->channel_count && !do_push; i++) {
        do_push = config_push_channel_valid(&cfg->channels[i]);
    }
    config_unlock();

    if (!do_email && !do_push) {
        log_line("未配置邮件或推送通道，短信仅记录在日志中");
        return;
    }

    notify_job_t *job = calloc(1, sizeof(notify_job_t));
    if (!job) {
        log_line("通知内存不足，丢弃");
        return;
    }
    job->slot = slot;
    job->do_email = do_email;
    job->do_push = do_push;
    job->kind = PUSH_KIND_SMS;

    /* 双卡 profile 在邮件主题/正文与推送正文前加卡号；单卡 profile tag 为空，
     * 拼出的字符串与旧版逐字节一致。label 可配留 P4。 */
    char tag[32];
    slot_tag(slot, tag, sizeof(tag));
    snprintf(job->sender, sizeof(job->sender), "%s", sender);
    snprintf(job->timestamp, sizeof(job->timestamp), "%s", timestamp);
    snprintf(job->message, sizeof(job->message), "%s%s", tag, message);
    snprintf(job->subject, sizeof(job->subject), "%s短信%.40s,%.150s", tag, sender, message);
    snprintf(job->body, sizeof(job->body), "%s来自：%.40s，时间：%.24s，内容：%.1900s", tag,
             sender, timestamp, message);
    enqueue(job);
    free(job);
}

void notify_call(int slot, const char *caller)
{
    const char *num = caller ? caller : "";
    app_config_t *cfg = config_lock();
    bool do_email = config_mail_active(cfg);
    bool do_push = false;
    for (int i = 0; i < cfg->channel_count && !do_push; i++) {
        do_push = config_push_channel_valid(&cfg->channels[i]);
    }
    config_unlock();

    if (!do_email && !do_push) {
        log_line("未配置邮件或推送通道，来电仅记录在日志中");
        return;
    }

    notify_job_t *job = calloc(1, sizeof(notify_job_t));
    if (!job) {
        log_line("通知内存不足，丢弃来电通知");
        return;
    }
    job->slot = slot;
    job->do_email = do_email;
    job->do_push = do_push;
    job->kind = PUSH_KIND_CALL;

    /* 默认文案：[联通卡] 来电：13800138000（仅通知，不接听）
     * 单卡 tag 为空，即「来电：13800138000（仅通知，不接听）」。
     * 自定义推送模板：{sender}=主叫号码，{message}=带标签的整行文案，时间/本机号/卡变量照旧。 */
    char tag[32];
    slot_tag(slot, tag, sizeof(tag));
    char ts[NOTIFY_TIME_MAX];
    time_t now = time(NULL);
    struct tm tm_local;
    localtime_r(&now, &tm_local);
    strftime(ts, sizeof(ts), "%y/%m/%d %H:%M:%S", &tm_local);

    snprintf(job->sender, sizeof(job->sender), "%s", num);
    snprintf(job->timestamp, sizeof(job->timestamp), "%s", ts);
    snprintf(job->message, sizeof(job->message), "%s来电：%.40s（仅通知，不接听）", tag, num);
    snprintf(job->subject, sizeof(job->subject), "%s来电：%.40s", tag, num);
    snprintf(job->body, sizeof(job->body), "%s来电：%.40s（仅通知，不接听），时间：%.24s", tag,
             num, ts);
    enqueue(job);
    free(job);
}

/* 通道是否符合本次筛选：ALL 全要，其余按是否依赖系统时间分两类 */
static bool channel_matches(const push_channel_t *ch, push_time_filter_t filter)
{
    if (filter == PUSH_FILTER_ALL) {
        return true;
    }
    const bool needs_time = push_channel_needs_time(ch);
    return filter == PUSH_FILTER_TIME_DEPENDENT ? needs_time : !needs_time;
}

void notify_system_ex(int slot, const char *title, const char *body, push_time_filter_t filter)
{
    app_config_t *cfg = config_lock();
    /* 加签通知单独发的那一份不能再带邮件，否则一封邮件会收到两次 */
    bool do_email = config_mail_active(cfg) && filter != PUSH_FILTER_TIME_DEPENDENT;
    bool do_push = false;
    for (int i = 0; i < cfg->channel_count && !do_push; i++) {
        const push_channel_t *ch = &cfg->channels[i];
        do_push = config_push_channel_valid(ch) && channel_matches(ch, filter);
    }
    config_unlock();

    if (!do_email && !do_push) {
        log_line("未配置邮件或推送通道，系统通知仅记录在日志中");
        return;
    }

    notify_job_t *job = calloc(1, sizeof(notify_job_t));
    if (!job) {
        log_line("通知内存不足，丢弃");
        return;
    }
    job->slot = slot;
    job->do_email = do_email;
    job->do_push = do_push;
    job->kind = PUSH_KIND_NOTICE;
    job->filter = filter;

    /* slot>=0 表示与具体卡相关（如 RESETPASS 结果）：双卡时同样加 [卡N]；
     * 系统级通知传 -1，保持无标签。单卡 tag 为空，内容逐字节不变（F23）。 */
    char tag[32];
    slot_tag(slot, tag, sizeof(tag));
    snprintf(job->sender, sizeof(job->sender), "%s%s", tag, title);
    snprintf(job->subject, sizeof(job->subject), "%s%s", tag, title);
    snprintf(job->body, sizeof(job->body), "%s%s", tag, body);
    snprintf(job->message, sizeof(job->message), "%s%s", tag, body);

    time_t now = time(NULL);
    struct tm tm_local;
    localtime_r(&now, &tm_local);
    strftime(job->timestamp, sizeof(job->timestamp), "%y/%m/%d %H:%M:%S", &tm_local);

    enqueue(job);
    free(job);
}

void notify_system(const char *title, const char *body)
{
    notify_system_ex(-1, title, body, PUSH_FILTER_ALL);
}

void notify_email(int slot, const char *subject, const char *body)
{
    app_config_t *cfg = config_lock();
    bool do_email = config_mail_active(cfg);
    config_unlock();
    if (!do_email) {
        log_line("邮件配置不完整，跳过发送");
        return;
    }

    notify_job_t *job = calloc(1, sizeof(notify_job_t));
    if (!job) {
        return;
    }
    job->slot = slot;
    job->do_email = true;
    /* 管理员命令结果等也按来源卡加前缀（双卡）；单卡 tag 为空，内容逐字节不变。 */
    char tag[32];
    slot_tag(slot, tag, sizeof(tag));
    snprintf(job->subject, sizeof(job->subject), "%s%s", tag, subject);
    snprintf(job->body, sizeof(job->body), "%s%s", tag, body);
    enqueue(job);
    free(job);
}

bool notify_drain(uint32_t timeout_ms)
{
    TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
    while (s_pending > 0 && xTaskGetTickCount() < deadline) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    return s_pending == 0;
}