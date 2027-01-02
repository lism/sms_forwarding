#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "core/config.h"

/** 通道是否依赖系统时间：钉钉/飞书配了加签密钥时用当前时间生成签名，
 *  NTP 未同步（时间还停在 1970）会被服务器拒签。 */
bool push_channel_needs_time(const push_channel_t *channel);

/** 按是否依赖系统时间筛选推送通道。 */
typedef enum {
    PUSH_FILTER_ALL = 0,        /* 全部启用通道 */
    PUSH_FILTER_INDEPENDENT,    /* 只发不依赖时间的通道（普通推送） */
    PUSH_FILTER_TIME_DEPENDENT, /* 只发依赖时间的通道（钉钉/飞书加签） */
} push_time_filter_t;

/** 推送文案类型：短信 / 系统通知 / 来电通知（P8）。 */
typedef enum {
    PUSH_KIND_SMS = 0,    /* 📱短信通知 ...（保持原样） */
    PUSH_KIND_NOTICE = 1, /* 🔔 标题 / 正文 */
    PUSH_KIND_CALL = 2,   /* 来电：号码（仅通知，不接听） */
} push_kind_t;

/**
 * 向单个通道推送（阻塞，含重试）。
 * @param title 短信/来电场景为发送者号码；系统通知场景为标题
 * @param kind  文案类型（见 push_kind_t）
 */
bool push_send_channel(const push_channel_t *channel, int slot, const char *title,
                       const char *message, const char *timestamp, push_kind_t kind);

/** 向筛中的已启用且配置有效的通道推送。 */
void push_send_all_filtered(int slot, const char *title, const char *message,
                            const char *timestamp, push_kind_t kind, push_time_filter_t filter);

/** 向所有已启用且配置有效的通道推送。 */
void push_send_all(int slot, const char *title, const char *message, const char *timestamp,
                   push_kind_t kind);

/* ---- 持久化待发队列（网络类失败后落 NVS，由 notify 空闲循环按退避重试） ---- */

/**
 * 初始化待发队列并加载 NVS 中上次未发完的条目。需在 NVS 初始化后、
 * notify 工作任务启动前调用。NVS 不可用时自动降级（只记普通日志）。
 */
void push_pending_init(void);

/**
 * 通知任务下一轮可阻塞等待的毫秒数（0 = 立即重试；0xFFFFFFFF = 没有待发项）。
 */
uint32_t push_pending_idle_ms(void);

/** 执行一次到期的待发重试（单条、单次 HTTP 尝试，不阻塞入队路径）。 */
void push_pending_retry_step(void);

/** 网络恢复时调用：让所有待发项尽快重试一次。 */
void push_pending_kick(void);
