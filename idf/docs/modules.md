# 模块说明

## core

### log（`core/log.h`）

串口控制台 + Web 环形缓冲（200 行 × 192 字节，超长行从 UTF-8 字符边界截断）双写。

| 接口 | 说明 |
|---|---|
| `log_init()` | 创建互斥锁 |
| `log_write(fmt, ...)` | 追加内容，不提交行（等价旧版 `logCapture`） |
| `log_line(fmt, ...)` | 提交整行（等价 `logCaptureLn`） |
| `log_append_json(sbuf_t*)` | 导出为 JSON 字符串数组，供 `/log` 使用 |

行内容按 UTF-8 字符边界截断，保证导出的 JSON 始终是合法 UTF-8。

### config（`core/config.h`）

- NVS 命名空间 `sms_config`，键名与 Arduino 版本逐一对应（升级不掉配置）；
- 全部访问都必须 `config_lock()` / `config_unlock()`（递归锁）；
- 修改后调用 `config_save_locked()` 落盘；
- 选网字段：`operator_mode`（0 自动/1 手动）、`operator_code`（PLMN）、`operator_act`（0=2G/2=3G/7=LTE）；
  NVS 键 `operatorMode`/`operatorCode`/`operatorAct`，前两个与 Arduino 版同名，升级可直接沿用；
- 提供 `config_push_channel_valid()`、`config_sender_is_admin()`、`config_sender_blocked()` 等语义接口。

### sbuf

动态字符串构建器，替代 Arduino `String` 拼接。OOM 时置 `oom` 标志并停止写入，不会崩溃。

### util

JSON 转义、URL 编码、Base64、HMAC-SHA256→Base64（钉钉/飞书签名）、UTC 毫秒时间戳。

## modem

### at_client

| 接口 | 说明 |
|---|---|
| `at_client_init()` | 安装 UART1（TX=3/RX=4/115200）+ 启动读任务 |
| `at_command()` | 发指令，收集应答直到 OK/ERROR/超时；期间 URC 转交回调 |
| `at_command_wait_for()` | 等到包含关键字的行（用于 `+MPING:` 这类上报） |
| `at_command_capture()` | 捕获含指定前缀的**整行原文**，用于 `+CGLA` 这类几 KB 的单行应答 |
| `at_send_pdu()` | `AT+CMGS=<len>` → 等 `>` → PDU+0x1A → 等 OK |
| `at_set_urc_handler()` | 注册 URC 回调 |

注意：
- 开始新事务时**不重置**行缓冲，避免丢弃只收到一半的 URC；
- 事务期间的非应答行入 8 条深的 URC 队列，由 `at_reader` 统一解析（单一消费者模型）；
- **空闲期也在读串口**：`read_line()` 的超时传 0 等于一次都不读（`while (now_ms() < deadline)`
  在 `deadline == now` 时恒不成立），所以 `pump_available()` 和 `at_reader` 都传 20ms。
  否则 `+CMT` 只能堆在 2 KB 的 UART 驱动缓冲里，等下一条命令事务开始才被捞出来
  （延迟取决于守护轮询，积压多了会溢出丢短信）；
- **OK 后继续收尾随行**：ML307A 会先回 `OK`、隔几百毫秒才吐数据行，早返回会让数据行错位到
  下一条命令的应答里。`at_command()` 在拿到 OK 后对「可能要数据行」的命令（调用方给了 resp，
  或命令含 `?`）再等最多 400ms 静默窗口；设置类命令（`at_command_ok`）不等待，
  否则初始化序列和每轮守护查询都会白慢 400ms；
- **每条 AT 交互压成一行日志**：`AT> 命令 → 应答摘要 [OK/ERROR/超时]`。
  这样 Web 日志页能看到完整 AT 往来（含飞行模式、ping、HTTP），又不会因逐行应答刷爆环形缓冲。
  URC 仍由 at_reader 单独记录；日志页有「AT指令」过滤 chip 只看交互。

### pdu

自实现 GSM 03.40：

- `pdu_encode_submit()`：纯 ASCII → GSM 7bit；含中文 → UCS2；号码自动补 `86` 并置国际 TON；
  返回 TPDU 字节数（`AT+CMGS` 参数），`-1` 参数非法，`-2` 超出单条容量。
- `pdu_decode_deliver()`：解析 SMSC/发送方（含字母数字型）/DCS/SCTS/UDL/UDH，
  输出 UTF-8 文本与长短信 `ref/part/total`。
- 解码校验（防止畸形 PDU 产生乱码通知）：时间戳范围（月 1-12、日 1-31、时分秒范围）、
  DCS 必须是文本编码（GSM7/UCS2）、UDL 与实际数据长度一致、UDH 长度自洽。任一不满足即返回失败。
- **7bit 长短信的 UDH 对齐**：6 字节 UDH = 48 bit，但 GSM 7bit 数据必须从下一个整 septet 边界
  （第 49 bit，即 7 个 septet）开始，中间那 1 bit 是填充位。按 48 bit 解会让每个字符错位 1 bit，
  解出来是 `¡Ñ§ΩΛ` 这类乱码（issue #37 的“邮件乱码”就是这个）。UDL 也要按
  `UDH septet 数 + 文本 septet 数` 校验，长度不符直接判畸形。
- **emoji / 非 BMP 字符**：UCS2 用 UTF-16 代理对表示。解码时把 `D800-DBFF` + `DC00-DFFF` 合成一个码点，
  落单的代理项替换成 U+FFFD；编码时把非 BMP 码点拆成代理对。不做这层处理会输出 CESU-8（`ED B9 89`），
  既显示成 `������`，又因为不是合法 UTF-8 让 `/log` 的 JSON 解析失败、网页日志页白屏。

### sms_assembler

- 5 组 × 10 段缓存，按 `(参考号, 发送方)` 聚合；
- 收齐立即合并；30 秒未收齐则强制合并并标注缺失分段；
- 缓存满时覆盖最旧的一组；
- 合并缓冲在堆上（5KB），因为该函数可能在栈很小的 `esp_timer` 任务中运行。

### modem（服务层）

- 作业队列（初始化 / 发送短信 / 原始 AT / ping / HTTP 访问 / 软重启 / 硬重启），作业对象在堆上传递；
- 初始化流程：EN 断电重启 → `AT` 握手 → `ATI` 识别型号 → `AT+CGACT=0,1`（ML307Y 跳过）
  → `apply_sms_config()`（`AT+CNMI=2,2,0,0,0` + `AT+CMGF=0`）→ `apply_apn()`
  → `AT+COPS`（按配置选网）→ `AT+CEREG?` 等注册 → 注册后再跑一次 `modem_sms_config_check()`；
- **APN**：`apply_apn()` 在选网之前下发。配置留空时 `AT+CGDCONT=1,"IP",""`（模组按 SIM 自动选择）
  并 `AT+CGAUTH=1,0` 清掉残留认证；手填时 `AT+CGDCONT=1,"IP","<apn>"`，若同时有用户名/密码则
  `AT+CGAUTH=1,1,"<user>","<pass>"`（PAP）。ML307Y 的 `AT+CGAUTH=?` 限制用户名/密码各 16 字符，
  网页与 `/save` 按这个上限校验；APN 含非法字符时只记日志、不改模组现有配置；
- **`+CNMI` 会被模组清掉，必须兜底复核**：实测 ML307Y 在 `AT+CFUN=1` 之后约 8 秒（SIM 重新
  `+CPIN: READY`）把 `+CNMI` 恢复成默认的 `0,0,0,0,0`，此后一条 `+CMT` 都不上报，日志毫无动静。
  `modem_sms_config_check()` 用 `AT+CNMI?` 读回校验（要求 mode=2、mt=2），不对就重新下发；
  `+CPIN: READY` 时置脏标记立即复核，平时由 netmon 每轮顺带查一次（内部每 10 轮约 10 分钟才真查）；
  `rf_cycle()` 在 `CFUN=1` 后先等 SIM READY、再多等 3 秒才配置，避开那次清零；
- `modem_ping_ip(ip)`：`AT+MPING="<ip>",30,1` → 解析延迟/TTL；默认目标 `qq.com`，
  `modem_ping()` 是其兼容包装。**不执行 CGACT**（见下方说明）；
- `modem_http_get(url)`：保号流量操作——`AT+MHTTPDEL=0` → `AT+MHTTPCREATE="<scheme>://<host>"`
  → HTTPS 时 `AT+MHTTPCFG="ssl",0,1,0` → `AT+MHTTPCFG="encoding",0,1,1`（路径用 hex）
  → `AT+MHTTPREQUEST=0,1,0,<path hex>` → 等 `+MHTTPURC: "content"/"err"` → 删除实例；
  返回收到的 body 字节数。公网可达性取决于 SIM 运营商（默认 cloudflare 网址在国内蜂窝网络下常不可达）。
- **ML307Y 禁止 CGACT**：这颗模组执行 `AT+CGACT=1,1` / `CGACT=0,1` 会触发重启，
  重启后可能长时间搜不到网。保号操作直接依赖注册后可用的数据连接，不手动开关。
- 初始化时打开 `AT+CREG=2` / `AT+CEREG=2`，注册状态变化会以 URC 出现在日志里（相同状态去重）；
- `detect_self_phone()`：初始化时执行 `AT+CNUM` 读取 SIM 卡本机号码。配置里 `self_phone` 为空
  才写入并落盘（NVS 键 `selfPhone`）；已手填则保留用户值，两者不一致只打一行日志提示；
  CNUM 无结果时保持为空，不报错（国内很多卡未写号码）。
- 初始化末尾 `apply_operator_selection()`：自动模式 `AT+COPS=0`；手动模式
  `AT+COPS=1,2,"<PLMN>",<AcT>`（Act：0=2G / 2=3G / 7=LTE），最多等 60 秒；失败只记日志、继续等注册。

### netmon（蜂窝网络守护）

- 每 60 秒用 `AT`、`AT+CPIN?`、`AT+CREG?`、`AT+CEREG?`、`AT+CSQ`、`AT+CFUN?` 检查一次，
  全部是**信令查询，不发短信、不激活数据连接，零资费**；每轮开头还会调一次
  `modem_sms_config_check()`（多数轮次只是空跑，不打 AT）；
- 连续 2 次确认未注册才判定掉线；已注册但连续 3 次 `CSQ=99`（读不到信号）同样视为射频卡死；
- 自愈阶梯：`AT+CFUN=4 → AT+CFUN=1 → AT+COPS`（射频重启 + 按配置重新选网；
  第 1 级的飞行模式保持时长按 TCP 式退避：首次 10 秒，每次失败翻倍，上限 5 分钟，
  注册恢复后回到 10 秒；
  自动模式 `AT+COPS=0`，手动模式重发 `AT+COPS=1,2,"<PLMN>",<AcT>`，不会把手动配置覆盖成自动）
  → `AT+CFUN=1,1`（软重启，不再断电）→ EN 引脚断电（硬重启）；
- 三级都失败算一轮，冷却 5 分钟后从第 1 级重来，避免无 SIM 卡时无休止断电；
- **模组独占操作窗口**（`modem_busy_*`，计数式）：切卡流程（管理员短信、sched 定时切卡、
  Web 手动切换）自管复位与驻网等待，窗口内守护暂停自愈升级，避免与切卡互踩——
  真机曾出现切卡后守护 EN 断电、模组上电不应答需冷断电恢复的教训；
  上层流程用 `try_begin` 互斥（同一时刻只允许一个切卡流程）；卡死判据用心跳：
  持有方在等待循环里 `kick`，心跳超 120 秒未刷新才放行自愈，与流程总时长解耦，
  正常长流程（最坏十几分钟）不会误放行、真泄漏也能及时恢复；
- 日常掉线自动重连**只写日志**；连续 5 轮（每轮含一次飞行模式重启 + 软/硬重启）都失败才发一次通知，
  内容包含掉线起始时间；之后若恢复，再发一条恢复通知；
- 用户手动开飞行模式（`CFUN=4`）时暂停检测，不会擅自把射频打开。

### modem_hw

EN 引脚（GPIO5，低电平断电）与板载 LED（GPIO8，低电平点亮）。

## net

- `wifi_start()`：STA 连接，20s 超时；断线后 3s 退避重连；账号 NVS 优先、Kconfig 兜底；
- `wifi_portal_start()`：没有任何账号、或连续 3 次连不上已保存的账号时，开热点
  `SMS-Forwarder-XXXX`（开放）+ 配网页 `http://192.168.4.1/`：扫描附近 2.4G 列表，
  保存后写 NVS `sms_wifi`（`ssid`/`pass`）并重启；`/*` 通配把手机探测请求 302 回首页；
  实现见 `net/wifi_portal.c`；
- `wifi_get_info()`：SSID/IP/网关/掩码/DNS/MAC/BSSID/信道/RSSI；
- `wifi_reconnect()`：供 Web “重启 WiFi” 使用；
- **静态 IP**：配置存在 `sms_config`（`netStatic` / `netIp` / `netGw` / `netMask` / `netDns`）。
  `wifi_apply_net_config()` 在 `esp_wifi_start()` 之前先 `esp_netif_dhcpc_stop()` 再 `esp_netif_set_ip_info()`；
  DHCP 停用后没有自动 DNS，`netDns` 留空时用网关。校验（`wifi_net_config_check()`）要求掩码连续、
  IP 与网关同网段、不是网络/广播地址，任一不满足只记日志并回退 DHCP，不会把设备锁死；
  网页 `/save` 与配网页共用这套校验。`wifi_reconnect()` 也会重新应用，所以改完点「重连 WiFi」即可生效；
  首次配网页默认 DHCP，选中「固定 IP」才展开地址输入框（回填当前配置，方便填错时改回来）。
- `wifi_kick()`：非阻塞踢一次重连，供心跳使用；
- `time_sync_start()`：SNTP（ntp.ntsc.ac.cn / ntp.aliyun.com / pool.ntp.org）；
  同时设置时区 `CST-8`（否则日志/通知里的时间会是 UTC，差 8 小时）；
  `sdkconfig.defaults` 里把 `CONFIG_LWIP_SNTP_MAX_SERVERS` 设为 3 —— lwIP 默认只存 1 个
  服务器，后两个源会被静默丢弃，主源不可达时不会切换；
- `time_sync_wait(ms)`：轮询等待同步完成（200ms 一次），返回是否已就绪。只给「启动通知」这类
  必须先有准确时间的场景用，别在任务循环里等；
- `heartbeat_start(cb, current_ip)`：周期自检（本机 Web + 外网），失败时重连/重启，并通过回调
  通知「IP 变化」「网络恢复」；配置项 `CONFIG_HEARTBEAT_HOST/PORT/INTERVAL_S`。
**mDNS（`net/mdns.h`）**

| 接口 / 配置 | 说明 |
|---|---|
| `net_device_name(out, cap)` | 设备名：优先 `CONFIG_MDNS_NAME`，否则 `sms-<MAC 后两字节>` |
| `net_mdns_start()` | `mdns_init` + 主机名 + 实例名 `SMS Forwarder` + `_http._tcp`/80；失败仅记日志 |
| `CONFIG_MDNS_NAME` | 留空按 MAC 自动生成（多台同固件也唯一）；填写时各设备必须不同 |
| 依赖 | 组件仓库 `espressif/mdns`（版本锁定在 `dependencies.lock`） |

## notify

- 队列 + 工作任务的异步通知模型，调用方只投递；
- `notify_sms()`：一条短信 → 邮件 + 所有有效推送通道（文案"📱短信通知"）；
- `notify_system()`：系统事件 → 邮件 + 所有有效推送通道（文案"🔔 标题"）；
- `notify_system_ex(title, body, filter)`：同上，但按「通道是否依赖系统时间」筛选
  （`push_time_filter_t`）。启动通知用它拆两条：`PUSH_FILTER_INDEPENDENT`（邮件 + 普通推送）
  立刻发，`PUSH_FILTER_TIME_DEPENDENT`（钉钉/飞书加签）等 NTP 同步后补发，后者不带邮件；
  `push_channel_needs_time()` 即判断通道是否配了加签密钥；
- 邮件是否发送由 `config_mail_active()` 判定：邮件开关 `mail_enabled` 打开 **且** SMTP 四项齐全；
  关闭开关后短信照常转发到推送通道，只是不再发邮件；
  用于启动、IP 变化、网络恢复、配置更新；
- `notify_email()`：仅邮件（管理员命令结果）；
- `notify_drain()`：重启前等待队列清空。

### email（SMTP）

- 465 端口隐式 TLS（`esp_tls` + CA bundle）；其它端口按明文处理（无 STARTTLS）；
- `AUTH LOGIN` 认证；主题非 ASCII 时按 RFC 2047 Base64 编码；正文 Base64 折行；
- 3 次尝试，认证失败立即停止。

### push（推送通道）

| 类型 | 值 | 关键字段 |
|---|---|---|
| POST JSON | 1 | url |
| Bark | 2 | url |
| GET | 3 | url |
| 钉钉机器人 | 4 | url + key1(secret，HMAC 签名) |
| PushPlus | 5 | key1(token) + key2(channel) |
| Server酱 | 6 | key1(sendkey) |
| 自定义模板 | 7 | url + 模板（`{sender}{message}{timestamp}{self_phone}`） |
| 飞书机器人 | 8 | url + key1(secret) |
| Gotify | 9 | url + key1(token) |
| Telegram | 10 | key1(chat_id) + key2(bot token)，url 可填反代前缀 |

本机号码 `self_phone` 由 `config.self_phone` 提供（后台手填，或启动时 AT+CNUM 自动获取）：
文本型通道（钉钉/飞书/PushPlus/Server酱/Gotify/Telegram）在文案末尾自动追加「本机号码: …」，
POST JSON 多一个 `self_phone` 字段，GET 多一个 `self_phone` 查询参数，Bark 追加到 body，
自定义模板用 `{self_phone}` 占位符自行摆放。

响应体业务码校验（钉钉/飞书/PushPlus/Server酱/Telegram）：`esp_http_client_perform()` 会把响应体读走，
所以响应体要在 `HTTP_EVENT_ON_DATA` 回调里自己攒一份，`esp_http_client_read_response()` 只能拿到空串。
重试只看「可能没送到」：传输层失败（status=0）、5xx、429 最多 3 次；2xx 已送达不再重试，
否则一条短信会推 2~3 条通知。

## forwarder

短信策略层，唯一知道“业务规则”的地方：

1. 黑名单命中 → 丢弃（支持 `+86` 前缀差异）；
2. 管理员号码 + `SMS:号码:内容` → 发短信并回执邮件；
3. 管理员号码 + `RESET` → 邮件通知 → 等待通知队列 → 硬重启模组 → 整机重启；
4. 管理员号码 + `RESETPASS` → 后台账号密码恢复默认（admin/admin123）并写入 NVS →
   `notify_system()` 发到所有已启用通道，正文带默认账号密码与设备地址，等待通知队列后返回；
5. 管理员号码 + `SWITCH:序号/ICCID`（序号 1 起、ICCID 完整或后 4 位；别名 `切卡:`,
   中英文与大小写/全半角冒号均可；只发 `SWITCH` 回执带序号的 ICCID 与运营商列表）→
   转发任务先申请模组独占窗口，再把参数副本交给 `sms_switch`。查询列表、读卡、
   启用、复位和等待驻网均在独立任务中执行，普通短信继续转发。模组复位期间可能暂时无法收信。
   目标有效且需要切换时，先推送「已开始切卡」，再通知启用失败、复位异常、驻网超时或成功。
   切换后停留在目标卡，不自动切回。目标已启用或尾号不唯一时只回执，不切卡。
   模组忙时拒绝新的切卡、管理员代发短信和重启命令并通知，避免排队后在另一张卡上执行。
6. 其它 → `notify_sms()`。

开机报告、管理员查询和参数错误回执共用「序号. ICCID — 运营商 [当前]」格式。
无运营商名时显示配置名称。`boot_esim` 最多等待约 180 秒才放弃启动读卡，
只要求模组初始化结束且空闲，无需已驻网。模组明确不支持时立即停止，
临时错误每隔 5 秒重试，含首次共尝试 3 次。只有读到非空列表才推送开机报告。
能力探测只缓存成功，开机读卡失败后仍可手动查询。

## sched（定时任务）

- 独立组件，NVS 命名空间 `sms_task`，最多 8 个任务；字段：类型（短信 / Ping / HTTP）、参数、
  下次执行时间（epoch 秒）、循环天数、上次执行时间
- 每 20 秒扫一次任务表；系统时间未同步（`time() < 2020`）时跳过并只记一次日志
- **到点即执行，过期的也补执行**：日志会写「已超时 N 分钟，补执行」，避免设备关机/重启错过任务
- 模组未就绪时保持待执行状态（不写 last、不推进 next），等网络恢复后再跑，不会白白消耗任务
- 指定 eSIM 的任务从读卡前到保号和可选切回结束一直持有独占窗口，即使目标已启用也一样。
  未驻网时不执行保号动作。切换失败时尽量恢复原卡，重试规则见 [定时任务接口](api.md)。
- 未指定 eSIM 的任务执行失败时只重试 1 次（间隔 30 秒）
- 循环任务：下次时间 = 原计划 + N 天，若已错过多个周期则直接跳到未来最近的节点，不补跑历史周期
- 单次任务执行完把 `next` 清零并停用，UI 显示「已结束」
- 每次执行结果都会调用 `notify_system()`：任务号、类型、详情、执行时间、下次执行时间

## ota（固件升级）

- 独立组件，分区为 `otadata` + 两个 app 槽（各 `0x1F0000`），nvs 位置/大小不变；
- **只支持网页手动上传**，不做自动下载/自动安装；
- 上传：`ota_begin(size)` 预检 → 首块 4 KB 校验 `esp_app_desc_t`
  （magic + `project_name == "sms_forwarder"`）→ `esp_ota_begin` 擦非活动槽 →
  流式 `esp_ota_write` → `esp_ota_end` → `esp_ota_set_boot_partition`；
- 失败、断电、连接中断都只影响非活动槽，当前固件照常启动；
- 版本号 = `PROJECT_VER`（构建时间 `YYYYMMDD.HHMM`，CI 注入），定宽可字典序比较；
- 回滚：开启 `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`，`ota_init()` 发现
  `ESP_OTA_IMG_PENDING_VERIFY` 就起确认任务，联网（含配网热点）稳定 45 秒后
  `esp_ota_mark_app_valid_cancel_rollback()`；一直连不上则下次复位自动回退；
- 版本检查**不在设备端**：打开后台即由浏览器 fetch `api.github.com/.../releases/latest`，读 Release 标题
  （CI 把标题写成 `YYYYMMDD.HHMM`）与 `assets` 里的下载地址，结果缓存进 `localStorage` 12 小时；
  设备不联网、不跑 TLS，`/ota_check` 接口与 8 KB 检查任务已删除（空闲堆 24 KB → 40 KB）；
- 组件只依赖 `core` / `app_update` / `bootloader_support` / `esp_app_format` / `net` / `notify`，
  不再需要 `esp_http_client` 与 `mbedtls`。

## esim（eSIM 管理）

- 通过模组逻辑通道指令 `AT+CCHO` / `AT+CGLA` / `AT+CCHC` 把 ES10b/ES10c 请求送进 eUICC，
  DER 编解码自己实现（只覆盖用到的定长 tag + 长度 + 值）；
- `esim_get_eid()`：`BF3E 03 5C 01 5A`；`esim_list_profiles()`：`BF2D` + tagList；
  `esim_enable_profile()`：`BF31 { A0 { 5A/4F, 81 01 refresh } }`；
- `esim_delete_profile()`：`BF33 { 5A/4F }`（**不套 `A0`**，套了 eUICC 回结果码 1）；
  先读列表拒删「使用中」的配置，没有 `BF34`（EuiccMemoryReset，会清空整张卡）；
- 组件内一把互斥锁，列表/切卡整段串行；临时缓冲全部走 heap（峰值约 11 KB），不占 httpd 栈；
- `esim_switch.c` 中的 `esim_enable_with_retry()` 统一处理 CAT busy，仅在结果码为 5 时关闭刷新重试一次。
  短信和定时任务用 `esim_switch_and_wait()` 完成启用、复位和驻网确认，复位与驻网总预算 390 秒，
  复位完成后最多再等 300 秒，每 5 秒检查一次。网页启用后仍由单独任务延迟 2 秒复位。
- 透传接口 `esim_channel_open/close/transmit` 供 `/esim/apdu` 使用，单条 APDU ≤255 字节；
- 飞行模式（`CFUN=4`）会把 UICC 一起断电，这时 `AT+CCHO` 只回错误码；打不开逻辑通道时
  会先查 `AT+CFUN?`，直接提示「请先关闭飞行模式」，避免被误判成没插卡；
- 十六进制/BCD/ICCID 与极简 DER 这些纯函数放在 `esim_codec.c`（不碰 AT、不持有状态），
  `esim.c` 只留 AT 通道与 ES10b/ES10c 业务流程。

## web

- 源码按资源拆分，新增接口放对应文件、处理函数统一在 `web_internal.h` 声明：
  - `web_server.c`：路由注册、Basic 认证、表单解析、/save /config /status /log；
  - `web_json.c`：统一 JSON 响应（`web_json_ok/fail`）与表格行；`web_at.c`：AT 应答取行/取字段；
  - `web_sms_api.c`：发短信、PDU 解码诊断；`web_query_api.c`：ATI/信号/SIM/驻网/WiFi 查询、原始 AT；
  - `web_modem_api.c`：保号 Ping/HTTP、飞行模式、模组重启、网络自检；
  - `web_sys_api.c`：重连 WiFi/重启、推送与邮件测试、定时任务；
  - `web_ota_api.c`：升级状态与上传；`web_esim_api.c`：eSIM 启停/删除/APDU 透传；
- `web_server_start()`：80 端口，Basic 认证，5 个 socket，LRU 清理，`max_uri_handlers = 40`（当前注册 34 条）；
- 首页：读取 `EMBED_TXTFILES` 内嵌的 `web/index.html`，替换 17 个 `%KEY%` 占位符，
  推送通道表单片段动态生成，按 2KB 分块发送；
- 长耗时接口用 `httpd_req_async_handler_begin()` 转独立任务，响应完成后
  `httpd_req_async_handler_complete()`；
- 请求体解析：`application/x-www-form-urlencoded`，字段按需更新（兼容旧版多表单提交）；
- 页面约 270 KB（内联 CSS/JS + 本地二维码解码库），`EMBED_TXTFILES` 打进固件，按 2 KB 分块发送；
- **中英双语**：`index.html` 内置 `I18N`（中文原文 → 英文，约 190 条）和 `I18N_FRAG`（拼接片段）；
  首次打开按 `navigator.languages` 判断（`zh*` → 中文，其它 → 英文），顶栏「自动 / 中文 / EN」可手动切，
  模式存 `localStorage.lang`。静态文案和动态渲染共用一套逻辑：`walkI18n()` 遍历文本与
  placeholder/title/aria-label，`MutationObserver` 监听新插入节点自动补翻，切回中文时从节点缓存的原串恢复。
  新增界面文案要同时补进字典，否则英文界面会残留中文。

### 界面结构（web/index.html）

单文件内联 CSS/JS，通过 EMBED_TXTFILES 固化进固件；服务端只负责分块输出，不再做占位符替换：

| 数据 | 来源 |
|---|---|
| 表单初值 | GET /config |
| 状态卡片 | GET /status（8 秒轮询，页面隐藏时暂停） |
| 日志 | GET /log（3 秒轮询，内容未变不重建 DOM） |

交互约定（避免按钮/标签/开关混用）：

- 侧栏只做页面切换，顺序固定，不随使用频率重排
- 按钮只表示动作，文字以动词开头（查询信号 / 保存账号 / 执行指令）
- 开关只用于持久化布尔值，旁边必须显示 开/关 或 已启用/已停用
- 开关统一用 `.sw`（44×24 轨道 + 18px 圆钮，`<label class="sw"><input type="checkbox"><i></i></label>`），
  必须作为 flex 行里的单项放置：外面套 `.row`，并给 `.sw` 加 `flex:none`；
  不要直接嵌进 `.field label`（`.field` 是纵向 flex，会把轨道压扁成只剩一个正圆）
- 查询结果固定写入当前页的「查询结果」面板，失败也显示原因
- 邮件卡片提供「测试邮件」按钮：用当前表单值调 `POST /mail_test` 发一封测试邮件，
  不要求先保存，失败原因通过 toast 显示
- 每个通道行提供「测试」按钮：用当前表单值调 `POST /push_test` 发一条测试消息，
  不用先保存、也不看「启用」开关，方便填完参数立刻验证；失败时 toast 直接显示原因
- 推送通道改动即进入「未保存」状态：底部悬浮保存条 + 卡片内提示，离开页面/刷新会二次确认；
  保存邮件、账号等其它配置不会冲掉正在编辑的通道
- 确认框按钮必须写具体动作（留在此页 / 放弃修改并离开 / 确定重启），主色高亮安全选项，
  危险动作使用红色描边，禁止只写“确定/取消”
- 日志：切到日志页立即贴到底部（先同步滚一次，再在数据回来后滚一次），不会先闪最旧的一屏；
  切换过滤 chip / 改搜索词后重渲染同样贴回底部（innerHTML 重建会把滚动位置归零）；
  只追加新行；用户上翻时不自动滚动，改为底部「N 条新日志」气泡；
  过滤 chip「全部/错误/短信/网络/通知/AT指令」，原始 AT 交互以 `AT>` 开头统一弱显示
- 开/关飞行模式后立即把模组就绪状态同步为 false，首页不再误报「已就绪」；
  关飞行模式后由 netmon 检测到重新注册再置 true
- 侧栏固定 9 个页面：概览 / 推送通道（邮件、推送通道、号码黑名单）/ 设备（选网配置、模组信息查询、维护）/
  eSIM 管理（EID、配置列表、切卡、二维码解析导入）/ 保号发送（发短信、Ping、HTTP 访问）/
  后台管理（账号、管理员号码）/ 日志（日志 + AT 指令）/
  固件升级（当前/最新版本、检查更新、上传 `*-ota.bin`，有新版本时导航项带红点）/ 关于项目；
  「发短信」并入保号页，「AT 指令」并入日志页，避免功能分散；
  固件升级页的强调色固定为黑色（`PAGES` 里 `mono:true`，覆盖 `--pri`/`--pri2`），与其余页面的彩色主题区分
- 邮件通道可关闭：邮件卡片右上角「启用」开关，关闭后 notify_sms/notify_system 只发推送通道，
  状态标签显示「已关闭」；NVS 键 `mailEnable` 缺失时按开启处理，老配置升级后行为不变
- 主题：深色 / 浅色 / 跟随系统（默认跟随），偏好存 localStorage
- 「关于」页展示项目开源地址（https://github.com/chenxuuu/sms_forwarding）、固件版本与设备信息
