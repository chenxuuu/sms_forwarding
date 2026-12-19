/**
 * @file sms_assembler.h
 * @brief 长短信（Concatenated SMS）合并。
 *
 * 单条短信直接回调；分段短信只按 (参考号, 发送者) 聚合 —— 上报段数不参与分组合并，
 * 否则个别网关同一条消息跨段 total 不一致时会把同一段拆成两个组。上报段数只当初始
 * 期望值，后续分段（含重复段、冲突段）上报了更大的总段数时取更大值，并按
 * SMS_CONCAT_MAX_PARTS 裁剪；收齐或超时后按顺序拼接并回调（缺失分段以 [缺失分段N] 标注）。
 */
#pragma once

#include "modem/pdu.h"

/* 一条长短信最多缓存的段数。3GPP 允许到 255，但真实网关极少超过 10 段；
 * 16 段约等于 1072 个 UCS2 字符 / 2448 个 GSM7 字符，足够覆盖正常长短信。
 * 每段预留 384B、5 个并发组，静态占用约 16×384×5 ≈ 30KB。段数再往上加，
 * 静态内存要同步涨，按需调整这一个宏即可。 */
#define SMS_CONCAT_MAX_PARTS 16
#define SMS_CONCAT_MAX_GROUPS 5
#define SMS_CONCAT_TIMEOUT_MS 30000

typedef void (*sms_complete_cb_t)(const char *sender, const char *text, const char *timestamp);

void sms_assembler_init(sms_complete_cb_t cb);
void sms_assembler_feed(const sms_deliver_t *msg);
void sms_assembler_reset(void);
