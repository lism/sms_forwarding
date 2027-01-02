#include <stdio.h>
#include <string.h>

#include "core/config.h"
#include "core/diag.h"
#include "core/health.h"
#include "sdkconfig.h"
#include "core/log.h"
#include "esim/esim.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "forwarder/forwarder.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "modem/modem.h"
#include "net/heartbeat.h"
#include "net/mdns.h"
#include "net/time_sync.h"
#include "net/wifi.h"
#include "net/wifi_portal.h"
#include "notify/notify.h"
#include "notify/push.h"
#include "ota/ota.h"
#include "sched/sched.h"
#include "web/web_server.h"

/** 启动通知里的加签通道最多等 NTP 多久；超时也照发（签名可能被服务器拒绝） */
#define BOOT_TIME_WAIT_MS 30000

/** 发送启动通知前等待外网可达：每 1 秒探测一次，最多等 25 秒 */
#define BOOT_NET_WAIT_MS 25000
#define BOOT_NET_RETRY_MS 1000
#define BOOT_NET_PROBE_TIMEOUT_MS 3000

/** 已保存账号连续启动连不上多少次后进配网模式：每次约 30 秒（等 20s + 10s 后重启），
 *  20 次约 10 分钟。路由器重启一般 1~3 分钟，不能一断就进配网让人重新配置。 */
#define WIFI_BOOT_FAILS_PORTAL 20

/**
 * 启动顺序（与旧 Arduino 固件保持一致，但 Web 更早可用）：
 *  1. 日志 + 配置（NVS）
 *  2. 通知任务 / 转发策略（先建好队列，短信不会丢）
 *  3. WiFi（20s 超时，失败重启重试）
 *  4. Web 服务（此时即可访问配置页面）
 *  5. NTP 时间同步（异步）
 *  6. 网络心跳（DHCP 换 IP / 断网自愈，并把新地址发邮件）
 *  7. 4G 模组初始化（慢，异步任务中执行）+ 蜂窝网络守护（掉线自动重连）
 *  8. 启动通知邮件
 */
static void on_net_event(heartbeat_event_t ev, const char *ip)
{
    char url[40];
    snprintf(url, sizeof(url), "http://%s/", ip);
    if (ev == HB_EVENT_IP_CHANGED) {
        forwarder_notify_device("设备网络地址已变化", "DHCP 重新分配了地址，请使用新地址访问", url);
    } else if (ev == HB_EVENT_RECOVERED) {
        /* 外网恢复：让持久化待发队列立即补发，不必等下一次退避定时 */
        push_pending_kick();
        forwarder_notify_device("设备网络已恢复", "网络心跳连续失败后已自动恢复", url);
    }
}

/**
 * 开机发送启动通知前等待外网可达：DNS + TCP 探测 heartbeat 目标主机。
 * 只影响启动通知这一条路径，不推迟 Web 服务/模组初始化；超时后照发，
 * 网络类失败由推送待发队列兜底继续重试。
 */
static void boot_wait_internet(void)
{
    int64_t start = esp_timer_get_time();
    int tries = 0;
    while (1) {
        tries++;
        if (net_probe_tcp(CONFIG_HEARTBEAT_HOST, CONFIG_HEARTBEAT_PORT,
                          BOOT_NET_PROBE_TIMEOUT_MS)) {
            if (tries > 1) {
                log_line("启动通知：外网已可达（第 %d 次探测成功）", tries);
            }
            return;
        }
        int64_t elapsed_ms = (esp_timer_get_time() - start) / 1000;
        if (elapsed_ms >= BOOT_NET_WAIT_MS) {
            log_line("启动通知：等待外网可达超时（%d 秒，探测 %d 次），仍发送启动通知",
                     BOOT_NET_WAIT_MS / 1000, tries);
            diag_event("启动等待外网超时%ds，仍发送启动通知", BOOT_NET_WAIT_MS / 1000);
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(BOOT_NET_RETRY_MS));
    }
}

/**
 * 模组自愈结果：只有「多轮重启仍连不上」和「之后恢复」才发通知，
 * 日常掉线重连不打扰用户（只在日志里记录）。
 */
static void on_modem_event(int slot, modem_net_event_t ev, const char *detail)
{
    char url[48];
    snprintf(url, sizeof(url), "http://%s/", wifi_ip());
    char body[288];
    snprintf(body, sizeof(body), "%s\n设备地址: %s", detail ? detail : "", url);
    /* 双卡时 notify_system_ex(slot) 会在标题/正文前加 [标签]/[卡N]；
     * 单卡 profile 不产生前缀，正文与 P4 之前保持一致。 */
    const char *title = ev == MODEM_NET_FAILED ? "4G 网络无法自动重连" : "4G 网络已恢复";
    notify_system_ex(slot, title, body, PUSH_FILTER_ALL);
}

typedef struct {
    bool ip_changed;
    char ip[16];
    char last_ip[16];
} boot_notice_t;

static boot_notice_t s_boot_notice;

/* 启动通知要发到哪几类通道：indep=不依赖时间（邮件/普通推送），time_dep=依赖时间（钉钉/飞书加签） */
static void boot_notice_targets(bool *indep, bool *time_dep)
{
    app_config_t *cfg = config_lock();
    bool i = config_mail_active(cfg);
    bool t = false;
    for (int n = 0; n < cfg->channel_count; n++) {
        const push_channel_t *ch = &cfg->channels[n];
        if (!config_push_channel_valid(ch)) {
            continue;
        }
        if (push_channel_needs_time(ch)) {
            t = true;
        } else {
            i = true;
        }
    }
    config_unlock();
    *indep = i;
    *time_dep = t;
}

/**
 * 双卡 profile 的启动通知汇总每卡状态（单卡保持原文案不变）。
 * 只读各自的 modem_ready()/modem_init_done()，不同 slot 之间不共享状态。
 * 卡标签/更细的文案留 P3。
 */
static void boot_modem_summary(char *out, size_t cap)
{
    out[0] = '\0';
    const int slots = modem_slot_count();
    if (slots <= 1) {
        return;
    }
    size_t used = 0;
    for (int i = 0; i < slots && used + 1 < cap; i++) {
        const char *st = modem_ready(i) ? "已就绪"
                          : (modem_init_done(i) ? "未就绪" : "初始化中");
        int n = snprintf(out + used, cap - used, "%s4G#%d %s", i ? "，" : "", i + 1, st);
        if (n < 0) {
            break;
        }
        used += (size_t)n;
        if (used >= cap) {
            used = cap - 1;
        }
    }
}

static void send_boot_notice(push_time_filter_t filter)
{
    char url[48];
    snprintf(url, sizeof(url), "http://%s/", s_boot_notice.ip);
    char mod[96];
    boot_modem_summary(mod, sizeof(mod));
    if (s_boot_notice.ip_changed) {
        char detail[192];
        snprintf(detail, sizeof(detail), "地址已变化：%s → %s%s%s", s_boot_notice.last_ip,
                 s_boot_notice.ip, mod[0] ? "；" : "", mod);
        forwarder_notify_device_ex("设备网络地址已变化", detail, url, filter);
    } else {
        char detail[160];
        snprintf(detail, sizeof(detail), "设备已启动%s%s", mod[0] ? "；" : "", mod);
        forwarder_notify_device_ex("短信转发器已启动", detail, url, filter);
    }
}

void app_main(void)
{
    log_init();
    log_line("=== 短信转发器启动（ESP-IDF）===");
#if CONFIG_SMSF_BOARD_DUAL_ML307A
    log_line("EXPERIMENTAL dual profile（CONFIG_SMSF_BOARD_DUAL_ML307A=y）：双卡链路；"
             "Web/调度/eSIM 仍以卡 1 为主");
#endif
    log_line("复位原因: %d，可用内存: %u KB", (int)esp_reset_reason(),
             (unsigned)(esp_get_free_heap_size() / 1024));

    config_init();
    diag_init();
    health_init();
    esp_reset_reason_t reset = esp_reset_reason();
    log_line("[HEALTH] boot_count=%u reset_reason=%d(%s) version=%s profile=%s heap_free=%uKB",
             (unsigned)health_boot_count(), (int)reset, health_reset_reason_text(reset),
             health_version(), health_profile_name(),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_8BIT) / 1024));
    diag_event("启动 v%s 复位=%s(%d) 启动次数=%u", health_version(),
               health_reset_reason_text(reset), (int)reset, (unsigned)health_boot_count());
    notify_init();
    forwarder_init();
    sched_init();
    ota_init(); /* 版本号、回滚确认、每日版本检查都在这里起步 */

    esp_err_t err = wifi_start(20000);
    if (err != ESP_OK) {
        /* 没账号立即进配网；已保存账号但连续多次启动都连不上（约 10 分钟，多半是
         * 路由器长时间断电/改了密码）才进配网，避免路由器重启几分钟就误入配网。 */
        bool need_portal = !wifi_configured() || wifi_boot_fails() >= WIFI_BOOT_FAILS_PORTAL;
        if (!need_portal) {
            log_line("WiFi 连接超时（连续第 %d 次），10 秒后重启重试...", wifi_boot_fails());
            vTaskDelay(pdMS_TO_TICKS(10000));
            esp_restart();
        }
        if (!wifi_configured()) {
            log_line("还没有 WiFi 账号，进入配网模式");
        } else {
            log_line("连续 %d 次连不上 %s，进入配网模式重新设置", wifi_boot_fails(), wifi_ssid());
        }
        if (wifi_portal_start() == ESP_OK) {
            diag_event("进入配网模式（启动连不上WiFi）");
            char hint[128];
            snprintf(hint, sizeof(hint), "手机连热点 %s（无密码），浏览器打开 http://192.168.4.1/",
                     wifi_portal_ssid());
            log_line("%s", hint);
            while (1) {
                /* 配网模式是 AP+STA：STA 仍按断线重连定时器重试。WiFi 恢复并拿到 IP 后
                 * 直接重启回到正常启动流程，不用用户再重新配一次网。配网页保存账号
                 * 后自己也会重启。 */
                vTaskDelay(pdMS_TO_TICKS(1000));
                const char *ip = wifi_ip();
                if (!(wifi_connected() && ip && ip[0] && strcmp(ip, "0.0.0.0") != 0)) {
                    continue;
                }
                /* 配网模式下 OTA 确认任务在启动 45 秒后会确认新固件；先等它确认完再
                 * 重启，免得把还没确认的 OTA 镜像复位回滚掉。 */
                TickType_t up = xTaskGetTickCount();
                TickType_t need = pdMS_TO_TICKS(55000);
                if (up < need) {
                    vTaskDelay(need - up);
                }
                ip = wifi_ip();
                if (wifi_connected() && ip && ip[0] && strcmp(ip, "0.0.0.0") != 0) {
                    log_line("配网期间 WiFi 已恢复（IP: %s），重启进入正常模式", ip);
                    diag_event("配网期间WiFi恢复，重启退出配网");
                    vTaskDelay(pdMS_TO_TICKS(300));
                    esp_restart();
                }
            }
        }
        log_line("配网模式启动失败，保持控制台可读（60 秒后重试提示）");
        while (1) {
            log_line("设备未配置 WiFi，无法联网");
            vTaskDelay(pdMS_TO_TICKS(60000));
        }
    }

    web_server_start();
    time_sync_start();
    net_mdns_start();

    /* 重启后的地址变化也能发现：和上次记录的地址比一比 */
    const char *ip = wifi_ip();
    char last_ip[16];
    bool had_last = config_state_get_last_ip(last_ip, sizeof(last_ip));
    bool ip_changed = had_last && strcmp(last_ip, ip) != 0;

    heartbeat_start(on_net_event, ip);
    modem_set_net_event_handler(on_modem_event);
    modem_start();
    esim_init();

#if CONFIG_SMSF_BOARD_DUAL_ML307A
    /* 双卡 profile 的内存诊断快照（单卡不打，保持日志逐字节不变）。
     * 注意 modem 初始化是异步的，这一行是 app_main 初始化完成时的即时值；
     * 待两卡都注册后可用 /status 或日志再核对稳态。 */
    log_line("DUAL HEAP: free=%uKB largest=%uKB min=%uKB",
             (unsigned)(esp_get_free_heap_size() / 1024),
             (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) / 1024),
             (unsigned)(esp_get_minimum_free_heap_size() / 1024));
#endif

    if (!ip_changed && !config_any_valid()) {
        log_line("尚未配置通知方式，请访问 http://%s/ 完成配置", ip);
        return;
    }

    s_boot_notice.ip_changed = ip_changed;
    snprintf(s_boot_notice.ip, sizeof(s_boot_notice.ip), "%s", ip);
    snprintf(s_boot_notice.last_ip, sizeof(s_boot_notice.last_ip), "%s",
             had_last ? last_ip : "");

    if (ip_changed) {
        log_line("地址已变化：%s → %s", last_ip, ip);
    } else {
        log_line("配置有效，发送启动通知，设备地址 http://%s/", ip);
    }

    bool indep = false, time_dep = false;
    boot_notice_targets(&indep, &time_dep);

    /* 发送前先等外网可达（只挡启动通知这条路径，最多 25 秒；超时照发） */
    if (indep || time_dep) {
        boot_wait_internet();
    }

    /* 没有加签通道，或时间已经就绪：一次发完，不用等 */
    if (!time_dep || time_sync_ready()) {
        send_boot_notice(PUSH_FILTER_ALL);
        return;
    }

    /* 钉钉/飞书加签要用当前时间算签名，只有它们值得等；邮件和普通推送先发出去 */
    if (indep) {
        log_line("先发送不依赖时间的通道，钉钉/飞书加签通道等 NTP 同步后再发");
        send_boot_notice(PUSH_FILTER_INDEPENDENT);
    } else {
        log_line("仅有钉钉/飞书加签通道，等待 NTP 时间同步后发送启动通知");
    }

    if (!time_sync_wait(BOOT_TIME_WAIT_MS)) {
        log_line("等待 NTP 同步超时（%d 秒），加签通道仍尝试发送，签名可能被服务器拒绝",
                 BOOT_TIME_WAIT_MS / 1000);
    }
    send_boot_notice(PUSH_FILTER_TIME_DEPENDENT);
}
