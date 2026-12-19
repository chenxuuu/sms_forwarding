#include "modem/sms_assembler.h"

#include <stdio.h>
#include <string.h>

#include "core/log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

/* 单个分段解码后的 UTF-8 文本上限。一条 UCS2 分段最多 70 字符≈210 字节；
 * 一条 GSM7 分段最多 160 字符，若整段都是占 2 字节 UTF-8 的字符≈320 字节；
 * 再留点余量取 384。 */
#define PART_TEXT_MAX 384

typedef struct {
    bool used;
    int ref;
    int total;          /* 实际参与拼接的段数（已按缓冲上限裁剪） */
    int total_reported; /* 网络上报的原始段数，作为分组合并的判据 */
    int received;
    char sender[PDU_SENDER_MAX];
    char timestamp[PDU_TIME_MAX];
    int64_t last_ms;    /* 最近一次收到分段的时刻，用于超时续期 */
    bool valid[SMS_CONCAT_MAX_PARTS];
    char parts[SMS_CONCAT_MAX_PARTS][PART_TEXT_MAX];
} concat_group_t;

static concat_group_t s_groups[SMS_CONCAT_MAX_GROUPS];
static sms_complete_cb_t s_cb;
static SemaphoreHandle_t s_mutex;
static esp_timer_handle_t s_timer;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static void group_clear(concat_group_t *g)
{
    g->used = false;
    g->ref = 0;
    g->total = 0;
    g->total_reported = 0;
    g->received = 0;
    g->last_ms = 0;
    g->sender[0] = '\0';
    g->timestamp[0] = '\0';
    for (int i = 0; i < SMS_CONCAT_MAX_PARTS; i++) {
        g->valid[i] = false;
        g->parts[i][0] = '\0';
    }
}

static void deliver(concat_group_t *g)
{
    /* 合并结果最大约 6KB，放堆上：这个函数可能运行在栈很小的 esp_timer 任务里 */
    char *merged = calloc(1, SMS_CONCAT_MAX_PARTS * PART_TEXT_MAX);
    if (!merged) {
        log_line("内存不足，无法合并长短信");
        return;
    }
    size_t merged_cap = SMS_CONCAT_MAX_PARTS * PART_TEXT_MAX;
    size_t used = 0;
    for (int i = 0; i < g->total; i++) {
        if (g->valid[i]) {
            size_t n = strlen(g->parts[i]);
            if (used + n + 1 < merged_cap) {
                memcpy(merged + used, g->parts[i], n);
                used += n;
                merged[used] = '\0';
            }
        } else {
            char miss[32];
            int n = snprintf(miss, sizeof(miss), "[缺失分段%d]", i + 1);
            if (used + (size_t)n + 1 < merged_cap) {
                memcpy(merged + used, miss, (size_t)n);
                used += (size_t)n;
                merged[used] = '\0';
            }
        }
    }
    if (s_cb) {
        s_cb(g->sender, merged, g->timestamp);
    }
    free(merged);
}

static void assembler_tick(void *arg)
{
    (void)arg;
    if (xSemaphoreTake(s_mutex, 0) != pdTRUE) {
        return;
    }
    int64_t now = now_ms();
    for (int i = 0; i < SMS_CONCAT_MAX_GROUPS; i++) {
        concat_group_t *g = &s_groups[i];
        if (g->used && now - g->last_ms >= SMS_CONCAT_TIMEOUT_MS) {
            if (g->received == 0) {
                /* 一段都没收进槽位：多半是分段号全部越界，或与别的消息撞了参考号。
                 * 这种空组别再吐一条「[缺失分段1][缺失分段2]…」，纯噪音。 */
                log_line("长短信组为空（ref=%d，应为 %d 段），丢弃不转发", g->ref,
                         g->total_reported);
            } else {
                log_line("长短信超时，强制转发不完整消息（ref=%d %d/%d）", g->ref,
                         g->received, g->total);
                deliver(g);
            }
            group_clear(g);
        }
    }
    xSemaphoreGive(s_mutex);
}

void sms_assembler_init(sms_complete_cb_t cb)
{
    s_cb = cb;
    memset(s_groups, 0, sizeof(s_groups));
    s_mutex = xSemaphoreCreateMutex();
    const esp_timer_create_args_t args = {
        .callback = assembler_tick,
        .name = "sms_concat",
    };
    esp_timer_create(&args, &s_timer);
    esp_timer_start_periodic(s_timer, 1000 * 1000);
}

void sms_assembler_reset(void)
{
    for (int i = 0; i < SMS_CONCAT_MAX_GROUPS; i++) {
        group_clear(&s_groups[i]);
    }
}

static concat_group_t *group_for(int ref, const char *sender, int total_reported)
{
    for (int i = 0; i < SMS_CONCAT_MAX_GROUPS; i++) {
        concat_group_t *g = &s_groups[i];
        /* 与原实现一致：只按 (参考号, 发送者) 归组。把上报段数也放进 key 会在
         * 个别网关同一条消息跨段 total 不一致时把一段拆到另一个组，反而丢字。 */
        if (g->used && g->ref == ref && strcmp(g->sender, sender) == 0) {
            return g;
        }
    }
    concat_group_t *slot = NULL;
    for (int i = 0; i < SMS_CONCAT_MAX_GROUPS; i++) {
        if (!s_groups[i].used) {
            slot = &s_groups[i];
            break;
        }
    }
    if (!slot) {
        slot = &s_groups[0];
        for (int i = 1; i < SMS_CONCAT_MAX_GROUPS; i++) {
            if (s_groups[i].last_ms < slot->last_ms) {
                slot = &s_groups[i];
            }
        }
        log_line("长短信缓存已满，覆盖最老槽位（丢掉 ref=%d，已收 %d/%d）", slot->ref,
                 slot->received, slot->total_reported);
    }
    group_clear(slot);
    slot->used = true;
    slot->ref = ref;
    snprintf(slot->sender, sizeof(slot->sender), "%s", sender);
    slot->total_reported = total_reported;
    slot->total = total_reported > SMS_CONCAT_MAX_PARTS ? SMS_CONCAT_MAX_PARTS : total_reported;
    slot->last_ms = now_ms();
    if (total_reported > SMS_CONCAT_MAX_PARTS) {
        log_line("长短信上报 %d 段，超过缓冲上限 %d，第 %d 段起无法缓存", total_reported,
                 SMS_CONCAT_MAX_PARTS, SMS_CONCAT_MAX_PARTS + 1);
    }
    return slot;
}

void sms_assembler_feed(const sms_deliver_t *msg)
{
    if (!msg->concat_total || msg->concat_total <= 1 || msg->concat_part <= 0) {
        if (msg->concat_total > 1 && msg->concat_part <= 0) {
            log_line("分段号非标准（part=%d，total=%d，ref=%d，发送方 %s）：疑似按 0 起编号，"
                     "无法与 1 起编号的段合并，按单条处理", msg->concat_part,
                     msg->concat_total, msg->concat_ref, msg->sender);
        }
        if (s_cb) {
            s_cb(msg->sender, msg->text, msg->timestamp);
        }
        return;
    }

    if (xSemaphoreTake(s_mutex, portMAX_DELAY) != pdTRUE) {
        return;
    }

    concat_group_t *g = group_for(msg->concat_ref, msg->sender, msg->concat_total);
    if (!g->timestamp[0]) {
        snprintf(g->timestamp, sizeof(g->timestamp), "%s", msg->timestamp);
    }

    int part = msg->concat_part;
    /* 网关把 total 少报时，以实际见到的最大段号为准；后续分段上报了更大的总段数也要跟上，
     * 否则先按小的 total 判「收齐」把组清掉，后面的段只能各自超时、吐一堆缺失占位。
     * 两者都按缓冲上限裁剪。 */
    int total_now =
        msg->concat_total > SMS_CONCAT_MAX_PARTS ? SMS_CONCAT_MAX_PARTS : msg->concat_total;
    int total_new = g->total;
    if (total_now > total_new) {
        total_new = total_now;
    }
    if (part > total_new && part <= SMS_CONCAT_MAX_PARTS) {
        total_new = part;
    }
    int idx = part - 1;
    if (idx < 0 || idx >= SMS_CONCAT_MAX_PARTS) {
        log_line("分段 %d/%d（ref=%d）超出缓冲上限 %d，未能缓存", part, msg->concat_total,
                 msg->concat_ref, SMS_CONCAT_MAX_PARTS);
    } else {
        /* 任何一段（含重复段/冲突段）上报了更大的总段数都要跟上：网关有时会先按短 total
         * 发一段、下一条才改成真实总段数，漏掉这个修正就会按旧 total 提前拼完、清组。 */
        if (total_new != g->total) {
            log_line("长短信总段数更新 %d -> %d（ref=%d）", g->total, total_new, g->ref);
            g->total = total_new;
        }
        if (!g->valid[idx]) {
            g->valid[idx] = true;
            snprintf(g->parts[idx], PART_TEXT_MAX, "%s", msg->text);
            g->received++;
            /* 只有真正缓存了新分段才续期：只要相邻两段间隔不到 30 秒，慢速到达也不会被
             * 中途超时切断；重复、冲突、越界的段不能把超时一直往后推。 */
            g->last_ms = now_ms();
            log_line("收到长短信分段 %d/%d（ref=%d，已收 %d）", part, msg->concat_total,
                     msg->concat_ref, g->received);
        } else if (strcmp(g->parts[idx], msg->text) == 0) {
            log_line("分段 %d 重复，忽略", part);
        } else {
            log_line("分段 %d 冲突（同序号不同内容，ref=%d），保留先到的", part, msg->concat_ref);
        }
    }

    if (g->received >= g->total) {
        log_line("长短信已收齐，开始合并转发");
        deliver(g);
        group_clear(g);
    }

    xSemaphoreGive(s_mutex);
}
