# 双卡（ML307A ×2）使用与构建说明

本文件汇总 `CONFIG_SMSF_BOARD_DUAL_ML307A=y` 与单卡 profile 的差异。
单卡 profile 的既有行为/文案仍以旧文档为准；只有明确说明“双卡”的部分才不同。

## 1. 构建

```powershell
cd idf

# 单卡（默认 sdkconfig，esp32c3）
idf.py build

# 双卡：独立 build 目录 + sdkconfig.dual；默认值要同时叠加两个文件
idf.py -B build-dual -DIDF_TARGET=esp32c3 `
  -DSDKCONFIG=sdkconfig.dual `
  -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.dual" build
```

说明：

- `sdkconfig.defaults.dual` 只有 `CONFIG_SMSF_BOARD_DUAL_ML307A=y`（以及 P7a 的可观测性选项）；
  两套默认值用分号叠加，**不是**二选一。
- 改了 `sdkconfig.defaults*` 后要删掉已有的 `sdkconfig` / `sdkconfig.dual` 再生成，
  否则 Kconfig 不会重新套用默认值。
- 产物：
  - 单卡：`idf/build/sms_forwarder.bin`
  - 双卡：`idf/build-dual/sms_forwarder.bin`
  两者的 `PROJECT_VER` 都是构建时间（CI 注入），网页「固件升级」读的是 app 内嵌版本。
- 分区表两 profile 共用 `idf/partitions.csv`（NVS 固定 `0x9000/0x6000`，双 app 槽各 `0x1F0000`）。

## 2. 烧录

首次/救砖（USB 串口，按实际改 COM）：

```powershell
idf.py -p COM3 flash
# 双卡
idf.py -B build-dual -p COM3 flash
```

手动分段（等价于 `idf.py flash`，merge 包不要写 `0x0`）：

| 偏移 | 内容 |
|---|---|
| `0x0` | bootloader.bin |
| `0x8000` | partition-table.bin |
| `0x10000` | ota_data_initial.bin |
| `0x20000` | app（`sms_forwarder.bin`） |

> **禁止把 merged bin 写到 `0x0`**：merged 包会用 `0xFF` 填满空隙，把 `0x9000` 的 NVS 配置抹掉。
> 老设备升级必须 `idf.py flash` 或按上表分段写。

## 3. OTA 包

网页「固件升级」只接受 **app 镜像**（不是 merged 包）。本地产出可区分的包名：

```powershell
New-Item -ItemType Directory -Force idf/dist | Out-Null
Copy-Item idf/build/sms_forwarder.bin      idf/dist/sms_forwarder-single-ota.bin
Copy-Item idf/build-dual/sms_forwarder.bin idf/dist/sms_forwarder-dual-ota.bin
```

- 上传前确认包内 `esp_app_desc_t.project_name == "sms_forwarder"`；OTA 代码会拒绝其它工程/merged 包。
- OTA 只写另一个 app 槽，**NVS 不动**：每卡 APN/选网/本机号/黑名单、SIM PIN、WiFi、定时任务、eSIM 配置都保留。
- 版本检查在浏览器侧（GitHub Release）；设备不联网检查。CI 只发布单卡包，双卡 OTA 包需自行构建并手动上传。
- 升级后新固件联网稳定 45 秒才 `esp_ota_mark_app_valid_cancel_rollback()`；升级中断电会回滚到旧槽。

## 4. 配置（按卡）

双卡 Web 顶部有「全部 / 卡1 / 卡2」筛选；各操作也接受 `sim=1|2`：

- 选网/APN/本机号/标签/黑名单：设备页/后台页按卡保存（NVS `s1*` / `s2*`）；
- 标签用于日志、通知前缀 `[标签]/[卡N]` 和推送模板 `{sim_label}`；
- 来电通知：每卡开关（NVS `s1call`/`s2call`，默认开），Web 设备页可分别开关；
- SIM PIN：每卡独立保存/自动解锁（后台不回显 PIN）；
- 定时任务：每任务有 `sim`，切换任务卡时 eSIM 下拉也读该卡；
- Web API：`/status` 的 `sims[]`、`/sendsms` `/ping` `/keepalive_http` `/flight` `/modem`、`/tasks` 等均支持 `sim`；
  缺省 `sim=1`，越界 HTTP 400。完整字段见 [api.md](api.md)。

### 4.1 每卡黑名单/APN 回退

旧固件升级时，旧的全局 APN/黑名单/号码会迁移到“旧固件实际驱动的卡”（双卡板是卡2）。
每卡字段优先；本卡黑名单为空时才回退全局黑名单。APN/选网/本机号改动在下次模组初始化（重启/切卡）生效。

## 5. eSIM

- eSIM 页顶部「卡1/卡2」选择；`GET/POST /esim?sim=N`、`POST /esim/apdu?sim=N`；
- 卡1 若是普通 SIM，显示「该卡不是 eUICC（普通 SIM）」；不影响卡2；
- 切换 profile 只软重启目标槽（约 20 秒），另一卡注册不断；
- 全局 eSIM 事务锁串行化跨卡读列表/切卡/删除/APDU；忙时返回「eSIM 正忙，请稍后」；
- PC 下载/删除：`tools/esim_bridge.py --sim 2 -- ... lpac ...`（默认 `--sim 1`）。

## 6. 网络守护/自愈与 RESET

- 每个 slot 一个 netmon：失败计数、退避、5 轮告警、飞行模式判定全按卡独立；
  卡1 切卡/软复位只暂停卡1 的自愈，卡2 照常检测。
- 用户手动开飞行模式的卡不会被 netmon 自动恢复；另一卡正常。
- 板载 LED 按“任一张卡离线”汇总点亮，全部恢复才熄灭。
- 管理员短信 `RESET`：
  - 双卡：逐卡 `modem_hard_reset(slot, 60s)`（EN 序列 + AT 探活 + `CFUN=1,1` 兜底），
    一张失败也继续下一张；随后发送带卡号前缀的通知，`notify_drain` 后整机重启；
  - 单卡：与旧版一致（通知 → drain → 硬复位唯一模组 → 重启）。
- **硬复位语义**：ML307 运行中拉低 EN 可能无法真正断电，代码只能探活后转 `AT+CFUN=1,1`；
  若模组彻底无响应需手动断电。网页 F8 帮助文字已说明，按钮行为未改。

## 7. 可观测性（P7a）

- `GET /health`（需 Basic 鉴权）返回：

```json
{"success":true,"uptime_s":1234,"reset_reason":"power_on","reset_code":1,
 "boot_count":7,"version":"20261225.0653","profile":"dual",
 "heap_free":53216,"heap_min":41000,"heap_largest":38912,
 "tasks":{"at_rd0":1420,"at_rd1":1388,"modem0":4100,"modem1":4050,
          "netmon0":2600,"netmon1":2580,"httpd":3000,"notify":5000,
          "forwarder":3800,"main":900}}
```

  - `tasks` 的值是 FreeRTOS **StackType_t 字数**（ESP32-C3 4 字节/字）；
  - 缺失的任务（例如单卡没有 `at_rd1`）直接不返回；
  - `boot_count` 存 NVS `sms_state` / `bootCount`，每次启动 +1；OTA 保留；
  - `reset_reason` 文本 + `reset_code`（`esp_reset_reason` 原码）。

- 启动日志：
  `[HEALTH] boot_count=... reset_reason=... version=... profile=... heap_free=...KB`
- 每 30 分钟（由 20 秒 sched 循环触发）：
  `[HEALTH] heap free=... min=... largest=... | task name=...`（单卡同，名字集合少两张卡）。

### 7.1 soak 轮询

```powershell
pwsh -File tools/soak_poll.ps1 -Device 192.168.1.50 -Hours 72 -OutFile soak-dual.csv
# 默认 admin/admin123、60 秒、HTTP 80；失败重试 3 次后记 POLL_FAIL
```

CSV 列：`timestamp,event,uptime_s,heap_free,heap_min,heap_largest,reset_reason,reset_code,boot_count,tasks,error`；
`event=OK/REBOOT/POLL_FAIL`，uptime 回退时记 REBOOT。

`/health` 依赖 `CONFIG_FREERTOS_USE_TRACE_FACILITY=y`（`sdkconfig.defaults` 已开启）；
关闭该项会导致 `uxTaskGetSystemState` 不可用。

## 8. 故障/测试注意

- 用 `/at?sim=N cmd=AT+CFUN=4` 开飞行模式：netmon 会把它当**用户手动飞行**并暂停该卡自愈；
  想模拟脱网自愈请用 `AT+CFUN=0` / `AT+COPS=2`。
- 双卡 RESET 最坏约 2 分钟（每卡硬复位 60 秒超时）；期间整机尚未重启，完成后统一重启。
- 模组控制台是 USB-Serial/JTAG；用普通串口工具打开可能复位芯片，抓日志用 `tools/serial_capture.py`。

## 9. 来电通知（P8）

### 9.1 真机 URC

ML307A 在 SIM1（slot0）接到来电时实测上报（SIM2 为仅数据 eSIM 漫游，预计无来电）：

```text
RING
+CLCC: 1,1,4,0,0,"13800138000",129,"",0,0
...
NO CARRIER
```

- `+CLCC` 字段按 3GPP TS 27.007：
  `<call_id>,<dir>,<stat>,<mode>,<mpty>,"<number>",<type>,"<alpha>",<priority>,<privacy>`；
- 来电振铃判据：`dir=1`（MT 被叫）、`stat=4`（incoming）；号码取第 6 字段（可能带 `+86`，按原文保留）；
- 没有 `+CLIP` URC；`AT+CLIP?` 是本地桩。`NO CARRIER` 表示挂断/未接/拒接；平时 `AT+CLCC` 只返回 `OK`。
- 固件**不发送 `ATA`/`ATH` 或任何接听/挂断指令**，只做通知。

### 9.2 状态机与去重

- 识别在 `at_client`（每 slot 独立实例）内完成，走现有 URC 分发/互斥，不阻塞 reader；回调只把
  `(slot, caller)` 非阻塞入队给 forwarder；
- `RING`：只记本 slot 振铃状态（日志/去重周期起点），不直接推送（此时没有号码）；
- `+CLCC`：仅 `dir=1 && stat=4 && number 非空` 时触发一次回调；同一振铃周期同一号码只回调一次；
- `NO CARRIER`：结束周期并清空去重；若丢失，90 秒安全超时或收到非 4 状态的 `+CLCC` 也会自动解除；
- 模组重新初始化时清空来电状态；号码用固定 32 字节缓冲，不做动态分配。

### 9.3 推送与配置

- 链路：`at_client` → `modem_set_call_handler` → `forwarder` 小队列（深度 2）→ 该卡 `call_notify`
  开关 → 该卡黑名单（复用 `config_sender_blocked`，支持去 `+86` 规则）→ `notify_call`（邮件 + 全部推送通道）；
- 默认文案：`[联通卡] 来电：13800138000（仅通知，不接听）`（单卡无 `[标签]` 前缀）；
- 自定义模板沿用现有推送模板变量：`{sender}`=主叫号码、`{message}`=带标签的整行文案，另有
  `{timestamp}`、`{self_phone}`、`{sim_slot}`、`{sim_label}`；
- 配置键：每卡 `s1call`/`s2call`（0/1，默认 1，旧配置缺键视为开启）；Web 设备页「来电通知」开关，
  `GET /status` 的 `sims[].call_notify` 与 `GET /config` 的 `modems[].call_notify` 可读。

### 9.4 顺手修补丁

- N1：`at_client.c` 的「URC 队列满」与「丢弃未收完半行」两条诊断日志改用 `MODEM_LOG_LINE`，
  双卡带 `[S1]/[S2]` 前缀（单卡逐字节不变）；
- N4：`do_init` 中 `apply_sms_config()` 成功时清零 `sms_cfg_fail_count` / `sms_cfg_backoff_tick`
  （原计数 >0 时写日志），避免成功后仍被降频跳过末尾复核；
- label UTF-8：`/save` 的 `s1label`/`s2label`/旧 `label` 校验合法 UTF-8 与长度，非法（如 GBK）拒绝并提示；
  加载 NVS 时发现非法旧标签也会忽略并记日志。
