#include "core/sms_history.h"

#include <stdio.h>
#include <string.h>

#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"

#define HISTORY_NS "sms_history"
#define HISTORY_COUNT_KEY "count"
#define HISTORY_NEXT_KEY "next"

static nvs_handle_t s_nvs;
static bool s_ready;
static int s_count;
static int s_next;

static esp_err_t save_record(int slot, const sms_history_record_t *record)
{
    char key[12];
    snprintf(key, sizeof(key), "h%d", slot);
    return nvs_set_blob(s_nvs, key, record, sizeof(*record));
}

void sms_history_init(void)
{
    s_ready = nvs_open(HISTORY_NS, NVS_READWRITE, &s_nvs) == ESP_OK;
    s_count = 0;
    s_next = 0;
    if (!s_ready) {
        return;
    }
    uint16_t count = 0, next = 0;
    if (nvs_get_u16(s_nvs, HISTORY_COUNT_KEY, &count) == ESP_OK &&
        count <= SMS_HISTORY_MAX) {
        s_count = count;
    }
    if (nvs_get_u16(s_nvs, HISTORY_NEXT_KEY, &next) == ESP_OK &&
        next < SMS_HISTORY_MAX) {
        s_next = next;
    }
}

esp_err_t sms_history_add(sms_history_kind_t kind, const char *sender,
                          const char *timestamp, const char *text, const char *raw_pdu)
{
    if (!s_ready) {
        return ESP_ERR_NOT_FOUND;
    }
    sms_history_record_t record = {0};
    record.kind = kind;
    record.received_at = esp_timer_get_time() / 1000000;
    snprintf(record.sender, sizeof(record.sender), "%s", sender ? sender : "");
    snprintf(record.timestamp, sizeof(record.timestamp), "%s", timestamp ? timestamp : "");
    snprintf(record.text, sizeof(record.text), "%s", text ? text : "");
    snprintf(record.raw_pdu, sizeof(record.raw_pdu), "%s", raw_pdu ? raw_pdu : "");

    esp_err_t err = save_record(s_next, &record);
    if (err != ESP_OK) {
        return err;
    }
    s_next = (s_next + 1) % SMS_HISTORY_MAX;
    if (s_count < SMS_HISTORY_MAX) {
        s_count++;
    }
    err = nvs_set_u16(s_nvs, HISTORY_COUNT_KEY, (uint16_t)s_count);
    if (err == ESP_OK) {
        err = nvs_set_u16(s_nvs, HISTORY_NEXT_KEY, (uint16_t)s_next);
    }
    if (err == ESP_OK) {
        err = nvs_commit(s_nvs);
    }
    return err;
}

int sms_history_count(void)
{
    return s_ready ? s_count : 0;
}

bool sms_history_get(int index, sms_history_record_t *out)
{
    if (!s_ready || !out || index < 0 || index >= s_count) {
        return false;
    }
    /* index 0 为最旧；next 指向下一个写入槽位。 */
    int oldest = s_count < SMS_HISTORY_MAX ? 0 : s_next;
    int slot = (oldest + index) % SMS_HISTORY_MAX;
    size_t len = sizeof(*out);
    char key[12];
    snprintf(key, sizeof(key), "h%d", slot);
    return nvs_get_blob(s_nvs, key, out, &len) == ESP_OK && len == sizeof(*out);
}

esp_err_t sms_history_clear(void)
{
    if (!s_ready) {
        return ESP_ERR_NOT_FOUND;
    }
    esp_err_t err = nvs_erase_all(s_nvs);
    if (err == ESP_OK) {
        err = nvs_commit(s_nvs);
    }
    if (err == ESP_OK) {
        s_count = 0;
        s_next = 0;
    }
    return err;
}
