/**
 * @file diag.h
 * @brief 持久化事件日志：把关键运行事件追加到 NVS 环形缓冲，掉电/重启不丢。
 *
 * 设计边界：
 *  - 容量固定（DIAG_CAPACITY 条，每条 ≤ DIAG_LINE_MAX 字节），写满后覆盖最旧；
 *  - 写入频率低：只在启动、网络、蜂窝、短信转发、推送、OTA 等关键节点调用；
 *  - 事件带时间戳：NTP 已同步用本地时间 `YYYYMMDD HH:MM:SS`，否则 `T+<uptime>s`；
 *  - NVS 不可用时降级为只写普通日志，绝不影响主流程与启动。
 *
 * 使用前必须在 config_init()（NVS 已初始化）之后调用 diag_init()。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#define DIAG_CAPACITY 32
#define DIAG_LINE_MAX 128 /* 包含结束符：单条事件最多 127 字节 */

/** 打开 NVS 命名空间 sms_diag（可重复调用；失败时功能降级）。 */
void diag_init(void);

/** 追加一条事件；格式同 printf。未初始化或 NVS 写入失败时只打普通日志。 */
void diag_event(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/** 当前可查询的事件条数（≤ DIAG_CAPACITY）。 */
int diag_event_count(void);

/** 环形缓冲容量（固定为 DIAG_CAPACITY）。 */
int diag_capacity(void);

/**
 * 取按时间从旧到新的第 index 条事件（0 = 最旧）。
 * 返回 false 表示越界、未初始化或该槽读取失败。
 */
bool diag_copy_line(int index, char *out, size_t cap);
