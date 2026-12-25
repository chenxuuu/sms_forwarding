#pragma once

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#define SMS_HISTORY_MAX 8
#define SMS_HISTORY_TEXT_MAX 1600
#define SMS_HISTORY_RAW_MAX 700
#define SMS_HISTORY_SENDER_MAX 40
#define SMS_HISTORY_TIME_MAX 32

typedef enum {
    SMS_HISTORY_SMS = 1,
    SMS_HISTORY_RAW_PDU = 2,
} sms_history_kind_t;

typedef struct {
    sms_history_kind_t kind;
    int64_t received_at;
    char sender[SMS_HISTORY_SENDER_MAX];
    char timestamp[SMS_HISTORY_TIME_MAX];
    char text[SMS_HISTORY_TEXT_MAX];
    char raw_pdu[SMS_HISTORY_RAW_MAX];
} sms_history_record_t;

void sms_history_init(void);
esp_err_t sms_history_add(sms_history_kind_t kind, const char *sender,
                          const char *timestamp, const char *text, const char *raw_pdu);
int sms_history_count(void);
bool sms_history_get(int index, sms_history_record_t *out);
esp_err_t sms_history_clear(void);
