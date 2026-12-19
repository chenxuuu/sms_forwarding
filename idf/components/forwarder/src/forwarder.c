#include "forwarder/forwarder.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/config.h"
#include "core/log.h"
#include "core/util.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esim/esim.h"
#include "modem/modem.h"
#include "modem/sms_assembler.h"
#include "notify/notify.h"

#define FWD_QUEUE_DEPTH 4
#define FWD_TEXT_MAX 1600
#define FWD_SENDER_MAX 40
#define FWD_TIME_MAX 32

typedef struct {
    char sender[FWD_SENDER_MAX];
    char timestamp[FWD_TIME_MAX];
    char text[FWD_TEXT_MAX];
} sms_event_t;

static QueueHandle_t s_queue;

/* SWITCH 切卡后等驻网的最长秒数，与 sched 定时切卡一致（漫游附着方差大） */
#define ADMIN_SWITCH_REG_WAIT_S 300

/* 独占窗口内等驻网：每 5 秒续一次心跳，守护不会误判卡死 */
static bool admin_wait_registered(int timeout_s)
{
    int waited = 0;
    while (waited < timeout_s) {
        modem_busy_kick();
        if (modem_ready()) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(5000));
        waited += 5;
    }
    modem_busy_kick();
    return modem_ready();
}

/* 大小写不敏感的前缀匹配（英文命令用：switch:/Switch: 都认） */
static bool starts_with_ci(const char *s, const char *prefix)
{
    size_t n = strlen(prefix);
    for (size_t i = 0; i < n; i++) {
        if (tolower((unsigned char)s[i]) != tolower((unsigned char)prefix[i])) {
            return false;
        }
    }
    return true;
}

/* 命中英文切卡命令前缀时返回参数指针：SWITCH: / switch: / SWITCH：(全角冒号) 都认 */
static const char *switch_arg(const char *cmd)
{
    if (starts_with_ci(cmd, "SWITCH:")) {
        return cmd + strlen("SWITCH:");
    }
    if (starts_with_ci(cmd, "SWITCH") && strncmp(cmd + strlen("SWITCH"), "：", 3) == 0) {
        return cmd + strlen("SWITCH") + 3; /* 全角冒号是 3 字节 UTF-8 */
    }
    return NULL;
}

/* 把配置列表排成带序号的文本（序号即 SWITCH 的参数，与网页 eSIM 页顺序一致） */
static void format_profile_list(char *buf, size_t cap, const esim_profile_t *list, int count)
{
    int n = 0;
    for (int i = 0; i < count && n >= 0 && (size_t)n < cap; i++) {
        n += snprintf(buf + n, cap - (size_t)n, "%d. %s（%s）%s\n", i + 1, list[i].name,
                      list[i].iccid, list[i].state == 1 ? " [当前]" : "");
    }
}

static bool iccid_ends_with(const char *iccid, const char *suffix)
{
    size_t a = strlen(iccid), b = strlen(suffix);
    return b > 0 && b <= a && strcmp(iccid + a - b, suffix) == 0;
}

/**
 * SWITCH 命令：远程切换 eSIM 配置，切完停在新卡上、不自动切回。
 * 目标按「序号 / ICCID」定位（ICCID 完整或后 4 位）——不按运营商名切（会重复、记不住）。
 * 不带参数（只发 SWITCH）时回执一份带序号的 ICCID 与运营商对照列表，照着发即可。
 * 整个过程持有模组独占窗口，与定时切卡/网页切卡互斥；
 * 结果走 notify_system() 回执（与 RESETPASS 一致，不另发短信）。
 */
static void handle_switch_command(const char *arg)
{
    char target[ESIM_NAME_MAX + 32];
    snprintf(target, sizeof(target), "%s", arg);
    util_trim(target);
    bool list_only = (target[0] == '\0');
    if (!modem_busy_try_begin()) {
        log_line("SWITCH 命令：模组正忙（其它切卡流程进行中），拒绝执行");
        notify_system("切卡命令失败", "模组正忙（其它切卡流程进行中），请稍后再试");
        return;
    }

    esim_profile_t *list = calloc(ESIM_MAX_PROFILES, sizeof(esim_profile_t));
    if (!list) {
        modem_busy_end();
        notify_system("切卡命令失败", "内存不足，无法读取 eSIM 配置列表");
        return;
    }
    char eid[40] = {0};
    int count = -1;
    esim_read_all(eid, sizeof(eid), list, ESIM_MAX_PROFILES, &count);
    if (count < 0) {
        char body[256];
        snprintf(body, sizeof(body), "读取 eSIM 配置失败：%s", esim_last_error());
        log_line("SWITCH 命令：%s", body);
        notify_system("切卡命令失败", body);
        free(list);
        modem_busy_end();
        return;
    }

    if (list_only) {
        char *body = malloc(1400);
        if (body) {
            int n = snprintf(body, 1400, "共 %d 条配置，回复 切卡:序号 或 切卡:ICCID 切换：\n", count);
            if (n > 0 && n < 1400) {
                format_profile_list(body + n, 1400 - (size_t)n, list, count);
            }
            notify_system("eSIM 配置列表", body);
            free(body);
        }
        free(list);
        modem_busy_end();
        return;
    }

    bool digits = true;
    for (const char *p = target; *p; p++) {
        if (*p < '0' || *p > '9') {
            digits = false;
            break;
        }
    }
    int target_idx = -1;
    char why[192] = {0};
    if (digits && strlen(target) <= 2) {
        int idx = atoi(target);
        if (idx >= 1 && idx <= count) {
            target_idx = idx - 1;
        } else {
            snprintf(why, sizeof(why), "序号 %s 超出范围（共 %d 条）", target, count);
        }
    } else if (digits) {
        for (int i = 0; i < count; i++) {
            if (strcmp(list[i].iccid, target) == 0) {
                target_idx = i;
                break;
            }
        }
        if (target_idx < 0 && strlen(target) >= 4) {
            int matches = 0;
            for (int i = 0; i < count; i++) {
                if (iccid_ends_with(list[i].iccid, target)) {
                    matches++;
                    target_idx = i;
                }
            }
            if (matches > 1) {
                target_idx = -1;
                snprintf(why, sizeof(why), "ICCID 后 %zu 位「%s」匹配到 %d 条，请用完整 ICCID",
                         strlen(target), target, matches);
            }
        }
        if (target_idx < 0 && !why[0]) {
            if (strlen(target) < 4) {
                snprintf(why, sizeof(why), "参数「%s」不支持：请用序号、完整 ICCID 或 ICCID 后 4 位",
                         target);
            } else {
                snprintf(why, sizeof(why), "未找到 ICCID 为「%s」的配置", target);
            }
        }
    } else {
        snprintf(why, sizeof(why),
                 "参数「%s」不支持：按序号或 ICCID 切卡（发 SWITCH 查带序号的 ICCID 与运营商列表）",
                 target);
    }
    if (target_idx < 0) {
        char *body = malloc(1400);
        if (body) {
            int n = snprintf(body, 1400, "%s\n当前列表：\n", why);
            if (n > 0 && n < 1400) {
                format_profile_list(body + n, 1400 - (size_t)n, list, count);
            }
            log_line("SWITCH 命令：%s", why);
            notify_system("切卡命令失败", body);
            free(body);
        }
        free(list);
        modem_busy_end();
        return;
    }
    char name[ESIM_NAME_MAX];
    char iccid[ESIM_ICCID_MAX];
    snprintf(name, sizeof(name), "%s", list[target_idx].name);
    snprintf(iccid, sizeof(iccid), "%s", list[target_idx].iccid);
    if (list[target_idx].state == 1) {
        char body[320];
        snprintf(body, sizeof(body), "配置「%s」（%s）已是当前启用配置，未切换", name, iccid);
        log_line("SWITCH 命令：%s", body);
        notify_system("切卡命令未执行", body);
        free(list);
        modem_busy_end();
        return;
    }
    free(list);

    int ecc = -1;
    esim_err_t e = esim_enable_profile(iccid, true, &ecc);
    if (e == ESIM_ERR_CARD && ecc == 5) {
        log_line("eSIM 切换返回 CAT busy，改为不带刷新重试");
        e = esim_enable_profile(iccid, false, &ecc);
    }
    if (e != ESIM_OK) {
        char body[320];
        snprintf(body, sizeof(body), "启用配置「%s」失败：%s", name, esim_last_error());
        log_line("SWITCH 命令：%s", body);
        notify_system("切卡命令失败", body);
        modem_busy_end();
        return;
    }
    log_line("SWITCH 命令：已启用「%s」（%s），软重启模组等驻网", name, iccid);
    modem_soft_reset(90000);
    bool reg = admin_wait_registered(ADMIN_SWITCH_REG_WAIT_S);
    char body[384];
    snprintf(body, sizeof(body), "已切换到「%s」（%s），%s。设备将停留在这张卡上。",
             name, iccid, reg ? "已驻网" : "但超时未驻网（漫游附着慢，可稍后在日志中确认）");
    log_line("SWITCH 命令：%s", body);
    notify_system(reg ? "eSIM 已切换" : "eSIM 已切换（未驻网）", body);
    modem_busy_end();
}

static void handle_admin_command(const char *sender, const char *text)
{
    (void)sender;
    char cmd[FWD_TEXT_MAX];
    snprintf(cmd, sizeof(cmd), "%s", text);
    util_trim(cmd);
    log_line("处理管理员命令: %s", cmd);

    if (util_starts_with(cmd, "SMS:")) {
        char *first = strchr(cmd, ':');
        char *second = first ? strchr(first + 1, ':') : NULL;
        if (!second) {
            log_line("SMS 命令格式错误，应为 SMS:号码:内容");
            notify_email("命令执行失败", "SMS 命令格式错误，正确格式: SMS:号码:内容");
            return;
        }
        *second = '\0';
        char *phone = first + 1;
        char *content = second + 1;
        util_trim(phone);
        util_trim(content);

        if (!phone[0] || !content[0]) {
            log_line("SMS 命令参数为空");
            notify_email("命令执行失败", "号码或内容为空");
            return;
        }

        log_line("目标号码: %s", phone);
        log_line("短信内容: %s", content);
        bool ok = modem_send_sms(phone, content, 30000);

        char body[768];
        snprintf(body, sizeof(body),
                 "管理员命令执行结果:\n命令: %.160s\n目标号码: %.32s\n短信内容: %.400s\n执行结果: %s",
                 cmd, phone, content, ok ? "成功" : "失败");
        notify_email(ok ? "短信发送成功" : "短信发送失败", body);
        return;
    }

    if (util_equals_ci(cmd, "RESETPASS")) {
        app_config_t *cfg = config_lock();
        snprintf(cfg->web_user, sizeof(cfg->web_user), "%s", DEFAULT_WEB_USER);
        snprintf(cfg->web_pass, sizeof(cfg->web_pass), "%s", DEFAULT_WEB_PASS);
        config_save_locked();
        config_unlock();

        log_line("执行 RESETPASS 命令：后台账号已重置为 %s，密码已重置为默认值", DEFAULT_WEB_USER);
        char body[384];
        int n = snprintf(body, sizeof(body),
                         "收到管理员短信，后台登录账号与密码已恢复默认：\n账号: %s\n密码: %s\n",
                         DEFAULT_WEB_USER, DEFAULT_WEB_PASS);
        char ip[16] = {0};
        if (n > 0 && (size_t)n < sizeof(body) && config_state_get_last_ip(ip, sizeof(ip))) {
            n += snprintf(body + n, sizeof(body) - (size_t)n, "设备地址: http://%s/\n", ip);
        }
        if (n > 0 && (size_t)n < sizeof(body)) {
            snprintf(body + n, sizeof(body) - (size_t)n, "请登录后立即修改密码。");
        }
        notify_system("后台密码已重置", body);
        notify_drain(15000);
        return;
    }

    if (util_equals_ci(cmd, "SWITCH") || strcmp(cmd, "切卡") == 0) {
        handle_switch_command("");
        return;
    }
    const char *sw = switch_arg(cmd);
    if (sw) {
        handle_switch_command(sw);
        return;
    }
    if (util_starts_with(cmd, "切卡:")) {
        handle_switch_command(cmd + strlen("切卡:"));
        return;
    }
    if (util_starts_with(cmd, "切卡：")) {
        handle_switch_command(cmd + strlen("切卡："));
        return;
    }

    if (util_equals_ci(cmd, "RESET")) {
        log_line("执行 RESET 命令，重启模组与整机");
        notify_email("重启命令已执行", "收到 RESET 命令，设备即将重启...");
        notify_drain(15000);
        modem_hard_reset(60000);
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    }

    log_line("未知命令: %s", cmd);
}

static void forwarder_task(void *arg)
{
    (void)arg;
    sms_event_t *ev = malloc(sizeof(sms_event_t));
    if (!ev) {
        vTaskDelete(NULL);
        return;
    }

    while (1) {
        if (xQueueReceive(s_queue, ev, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        log_line("=== 处理短信 ===");
        log_line("发送者: %s", ev->sender);
        log_line("时间戳: %s", ev->timestamp);
        log_line("内容: %s", ev->text);
        log_line("===============");

        if (config_sender_blocked(ev->sender)) {
            log_line("发送者在号码黑名单中，忽略该短信");
            continue;
        }

        if (config_sender_is_admin(ev->sender)) {
            char trimmed[FWD_TEXT_MAX];
            snprintf(trimmed, sizeof(trimmed), "%s", ev->text);
            util_trim(trimmed);
            if (util_starts_with(trimmed, "SMS:") || util_equals_ci(trimmed, "RESET") ||
                util_equals_ci(trimmed, "RESETPASS") || switch_arg(trimmed) != NULL ||
                util_equals_ci(trimmed, "SWITCH") || strcmp(trimmed, "切卡") == 0 ||
                util_starts_with(trimmed, "切卡:") || util_starts_with(trimmed, "切卡：")) {
                handle_admin_command(ev->sender, ev->text);
                continue;
            }
        }

        notify_sms(ev->sender, ev->text, ev->timestamp);
    }
}

static void on_sms_complete(const char *sender, const char *text, const char *timestamp)
{
    if (!s_queue) {
        return;
    }
    sms_event_t ev = {0};
    snprintf(ev.sender, sizeof(ev.sender), "%s", sender);
    snprintf(ev.timestamp, sizeof(ev.timestamp), "%s", timestamp);
    /* 曾经的静默截断：正文超过 FWD_TEXT_MAX 时 snprintf 直接砍尾、不留痕迹，
     * 看起来就像“后面的段丢了”。至少打一行日志区分“转发层截断”与“合并没有收到段”。 */
    size_t text_len = strlen(text);
    if (text_len >= sizeof(ev.text)) {
        log_line("合并正文 %u 字节，超过转发上限 %u，超长部分被截断（不是分段丢失）",
                 (unsigned)text_len, (unsigned)sizeof(ev.text));
    }
    snprintf(ev.text, sizeof(ev.text), "%s", text);
    if (xQueueSend(s_queue, &ev, pdMS_TO_TICKS(1000)) != pdTRUE) {
        log_line("转发队列已满，丢弃短信");
    }
}

void forwarder_init(void)
{
    s_queue = xQueueCreate(FWD_QUEUE_DEPTH, sizeof(sms_event_t));
    if (!s_queue) {
        log_line("转发队列创建失败");
        return;
    }
    xTaskCreate(forwarder_task, "forwarder", 6144, NULL, 3, NULL);
    sms_assembler_init(on_sms_complete);
    log_line("短信转发策略已就绪");
}

/**
 * 开机 eSIM 报告：模组初始化是异步的，这里轮询等到能读出配置为止（最长约 3 分钟），
 * 推送一份「序号. ICCID — 运营商 [当前]」列表，让机主不用发 SWITCH 也知道编号对照。
 * 读不到（无 eUICC/模组异常）只记日志，不发空通知。
 */
static void boot_esim_notice_task(void *arg)
{
    (void)arg;
    esim_profile_t *list = calloc(ESIM_MAX_PROFILES, sizeof(esim_profile_t));
    if (!list) {
        vTaskDelete(NULL);
        return;
    }
    int count = -1;
    char eid[40] = {0};
    for (int i = 0; i < 36 && count < 0; i++) {
        esim_read_all(eid, sizeof(eid), list, ESIM_MAX_PROFILES, &count);
        if (count < 0) {
            vTaskDelay(pdMS_TO_TICKS(5000));
        }
    }
    if (count > 0) {
        char *body = malloc(1400);
        if (body) {
            int n = snprintf(body, 1400, "设备启动，当前 eSIM 共 %d 条配置：\n", count);
            for (int i = 0; i < count && n > 0 && n < 1400; i++) {
                const char *op = list[i].provider[0] ? list[i].provider : list[i].name;
                n += snprintf(body + n, 1400 - (size_t)n, "%d. %s — %s%s\n", i + 1,
                              list[i].iccid, op, list[i].state == 1 ? " [当前]" : "");
            }
            notify_system("eSIM 配置（ICCID 与运营商）", body);
            free(body);
        }
    } else {
        log_line("开机 eSIM 报告：未能读取配置列表，跳过通知");
    }
    free(list);
    vTaskDelete(NULL);
}

void forwarder_boot_esim_notice(void)
{
    xTaskCreate(boot_esim_notice_task, "boot_esim", 6144, NULL, 3, NULL);
}

void forwarder_notify_device_ex(const char *title, const char *detail, const char *device_url,
                                push_time_filter_t filter)
{
    char body[256];
    snprintf(body, sizeof(body), "%s\n设备地址: %s", detail ? detail : "",
             device_url ? device_url : "");
    notify_system_ex(title, body, filter);
}

void forwarder_notify_device(const char *title, const char *detail, const char *device_url)
{
    forwarder_notify_device_ex(title, detail, device_url, PUSH_FILTER_ALL);
}
