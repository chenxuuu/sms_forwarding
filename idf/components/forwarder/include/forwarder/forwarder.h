/**
 * @file forwarder.h
 * @brief 短信转发策略层：黑名单过滤、管理员命令、邮件/推送分发。
 *
 * 位于 modem（只负责收发）与 notify（只负责发出去）之间，是唯一的业务策略位置。
 */
#pragma once

#include "notify/push.h"

/** 启动转发任务，并接管 modem 收到的完整短信。 */
void forwarder_init(void);

/** 发送带设备地址的通知邮件（启动通知、配置变更通知）。 */
void forwarder_notify_device(const char *title, const char *detail, const char *device_url);

/** 同上，但只发符合 filter 的通道（启动时加签通道要等 NTP，先用它把其余通道发掉）。 */
void forwarder_notify_device_ex(const char *title, const char *detail, const char *device_url,
                                push_time_filter_t filter);

/** 启动后异步等 eSIM 可读，推送一份全部配置的 ICCID 与运营商列表（每次开机一次）。 */
void forwarder_boot_esim_notice(void);
