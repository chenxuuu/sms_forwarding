#pragma once

#include <stdbool.h>

#include "core/config.h"
#include "core/sbuf.h"

/**
 * 根据 Server酱 SendKey 构造推送 URL（支持 Max / SC3 / Turbo）：
 *  - scx-<uid>-<key>  -> https://<uid>.max.ft07.com/<sendkey>.send（严格区分大小写）
 *  - sctp<uid>t...    -> https://<uid>.push.ft07.com/send/<sendkey>.send
 *  - 其他（如 SCT...） -> https://sctapi.ftqq.com/<sendkey>.send
 * SendKey 为空或 scx-/sctp 前缀格式非法时返回 false，不回退到旧域名，且错误文案不含原始密钥。
 */
bool push_build_serverchan_url(const char *sendkey, sbuf_t *url_out, const char **err_out);

/** 通道是否依赖系统时间：钉钉/飞书配了加签密钥时用当前时间生成签名，
 *  NTP 未同步（时间还停在 1970）会被服务器拒签。 */
bool push_channel_needs_time(const push_channel_t *channel);

/** 按是否依赖系统时间筛选推送通道。 */
typedef enum {
    PUSH_FILTER_ALL = 0,        /* 全部启用通道 */
    PUSH_FILTER_INDEPENDENT,    /* 只发不依赖时间的通道（普通推送） */
    PUSH_FILTER_TIME_DEPENDENT, /* 只发依赖时间的通道（钉钉/飞书加签） */
} push_time_filter_t;

/**
 * 向单个通道推送（阻塞，含重试）。
 * @param title 短信场景为发送者号码；系统通知场景为标题
 * @param is_notice false=短信通知文案，true=系统通知文案
 */
bool push_send_channel(const push_channel_t *channel, const char *title, const char *message,
                       const char *timestamp, bool is_notice);

/** 向筛中的已启用且配置有效的通道推送。 */
void push_send_all_filtered(const char *title, const char *message, const char *timestamp,
                            bool is_notice, push_time_filter_t filter);

/** 向所有已启用且配置有效的通道推送。 */
void push_send_all(const char *title, const char *message, const char *timestamp, bool is_notice);
