#include "esim/esim.h"

#include <stdio.h>

#include "core/log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "modem/modem.h"

/* 漫游卡曾在复位后 180 秒仍未附着。保留 90 秒复位和额外 300 秒驻网的总预算。 */
#define RESET_BUDGET_MS 90000
#define REG_WAIT_MS 300000

esim_err_t esim_enable_with_retry(const char *id)
{
    int ecc = -1;
    modem_busy_kick();
    esim_err_t err = esim_enable_profile(id, true, &ecc);
    modem_busy_kick();
    if (err == ESIM_ERR_CARD && ecc == 5) {
        log_line("eSIM 切换返回 CAT busy，改为不带刷新重试");
        err = esim_enable_profile(id, false, &ecc);
        modem_busy_kick();
    }
    return err;
}

esim_switch_result_t esim_switch_and_wait(const char *id, char *why, size_t cap)
{
    if (esim_enable_with_retry(id) != ESIM_OK) {
        snprintf(why, cap, "%s", esim_last_error());
        return ESIM_SWITCH_ENABLE_FAILED;
    }

    log_line("eSIM 已启用，软重启模组等驻网");
    /* 慢复位可用掉部分驻网预算。等到本次作业结束再查 ready，避免读到旧卡状态。 */
    const TickType_t start = xTaskGetTickCount();
    const TickType_t total = pdMS_TO_TICKS(RESET_BUDGET_MS + REG_WAIT_MS);
    modem_reset_result_t reset = modem_soft_reset_ex(RESET_BUDGET_MS + REG_WAIT_MS);
    modem_busy_kick();
    if (reset == MODEM_RESET_FAILED || reset == MODEM_RESET_TIMEOUT) {
        snprintf(why, cap, "%s", reset == MODEM_RESET_TIMEOUT
                     ? "配置已启用，等待模组复位超时，请查看设备日志"
                     : "配置已启用，模组复位失败，请手动重启模组");
        return ESIM_SWITCH_RESET_FAILED;
    }

    const TickType_t after_reset = xTaskGetTickCount();
    while (reset != MODEM_RESET_READY && !modem_ready()) {
        TickType_t now = xTaskGetTickCount();
        TickType_t elapsed = now - start;
        TickType_t waiting = now - after_reset;
        if (elapsed >= total || waiting >= pdMS_TO_TICKS(REG_WAIT_MS)) {
            snprintf(why, cap, "配置已启用，模组已复位，但驻网超时（漫游附着可能较慢）");
            return ESIM_SWITCH_REG_TIMEOUT;
        }
        TickType_t left = total - elapsed;
        if (left > pdMS_TO_TICKS(REG_WAIT_MS) - waiting) {
            left = pdMS_TO_TICKS(REG_WAIT_MS) - waiting;
        }
        vTaskDelay(left < pdMS_TO_TICKS(5000) ? left : pdMS_TO_TICKS(5000));
        modem_busy_kick();
    }
    if (why && cap) {
        why[0] = '\0';
    }
    return ESIM_SWITCH_OK;
}
