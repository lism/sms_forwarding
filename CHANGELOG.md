# Changelog

版本号规则：`YYYYMMDD.HHMM`（`PROJECT_VER`，CI/构建注入），字符串可直接比较新旧。
单/双卡固件共用版本号，构建目录/包名区分：
`sms_forwarder-single-ota.bin` / `sms_forwarder-dual-ota.bin`。

## 2026-12-31（WiFi 断网不再误重启、不再误入配网）

- 心跳本机 Web 自检：`wifi_connected()` 为假或没有有效 IP 时不计入「本机 Web 无响应」，
  清零计数并跳过自检（此前 WiFi 一断约 90 秒就被 `esp_restart()`，启动时 WiFi 还没恢复又连续失败）。
- 外网探测失败后的 `wifi_kick()` 仅在 WiFi 已连接时调用；未连接时交给 `wifi.c` 的 3 秒断线重连定时器。
- 配网触发阈值由连续 3 次启动失败放宽到 20 次（`WIFI_BOOT_FAILS_PORTAL`，每次约 30 秒，约 10 分钟），
  路由器重启 1~3 分钟不再被当成「要重新配网」。
- 配网模式（AP+STA）下 STA 仍在后台重连：恢复并拿到 IP 后，启动满约 55 秒（等 `ota_confirm` 的 45 秒
  确认窗口过去）自动 `esp_restart()` 回到正常模式，不用重新配网。
- 文档同步：`idf/docs/architecture.md`、`build-flash.md`、`modules.md`、`idf/README.md`、`README.md`、`AGENTS.md`。
- 烧录说明补强（`build-flash.md`、`README.md`、`README.en.md`、CI Release 说明）：**已有配置的设备禁止烧
  `*-merged.bin` 整片包**——它从 `0x0` 覆盖到 app 末尾，会把 `0x9000` 的 NVS（WiFi 账号、推送通道、SIM 标签/APN/
  本机号/来电通知、SIM PIN、黑名单、定时任务）抹成 0xFF，重启后进入配网模式只能重新配网；升级请用网页 OTA
  `*-ota.bin`（不动 NVS）、`idf.py flash`，或 esptool 只写 `0x0/0x8000/0x20000`。CI 发布说明同步改为同时列出
  单卡/双卡 merged 与 ota 包，并修正「CI 只发单卡包」的过期描述。

## 2026-12-29（CI 每日发布 + 网页 OTA 指向 fork）

- `.github/workflows/firmware.yml`：新增每日定时（UTC 00:00，北京时间 08:00）自动构建并发布；
  每次发布同时构建单卡与双卡 profile（`sms_forwarder-single-{merged,ota}.bin`、
  `sms_forwarder-dual-{merged,ota}.bin` + `latest.json`），Release 标题为版本号 `YYYYMMDD.HHMM`，
  tag 为 `v<版本号>`；PR 仅编译不发布。推送到 master 或手动 `workflow_dispatch` 同样触发。
- 网页「固件升级」版本检查改查本 fork（`lism/sms_forwarding`）的 latest release，
  并按本机单/双卡 profile 选择对应的 OTA 资产（保留旧 `sms_forwarder-ota.bin` 回退）。
- 网页 eSIM 切卡提示条：驻网完成后更新为完成态、超时改为超时提示，不再一直停留在「正在重新注册网络」。
- 修复 `idf/CMakeLists.txt` 不识别环境变量 `PROJECT_VER` 的问题：此前 CI 传入的版本号没生效，
  固件内置版本号退回到实际构建时刻，和 Release 标题/版本号不一致；现在两者一致。

## 2026-12-25（P8，来电通知，代码已合入、待 soak 结束后烧录验收）

- 新增来电通知：`at_client` 识别 `RING` / `+CLCC(dir=1,stat=4)` / `NO CARRIER`，
  同一振铃周期同号码去重，90 秒超时或非 4 状态自动解除；**只通知，绝不 `ATA`/`ATH`**。
- 来电事件经 modem → forwarder 小队列 → `notify_call`（邮件 + 全部推送通道），默认文案
  `[联通卡] 来电：13800138000（仅通知，不接听）`；复用 `[标签]`、`{sim_slot}`/`{sim_label}`、
  `{sender}`/`{message}` 与每卡 `self_phone`；受每卡黑名单（含 `+86` 规则）约束。
- 每卡开关 `call_notify`（NVS `s1call`/`s2call`，默认开）；`/save`、`/status.sims[].call_notify`、
  `/config.modems[].call_notify` 与设备页「来电通知」开关/中英文案。
- 修补：N1 两条 modem 诊断日志补 `[S1]/[S2]`；N4 `do_init` 下发成功清零 `sms_cfg_fail_count`；
  `/save` 的 `s1label`/`s2label`/旧 `label` 增加合法 UTF-8 与长度校验（非法如 GBK 拒绝）。
- 文档：`idf/docs/api.md`、`idf/docs/dual-card.md`（P8 章节与真机 URC 格式）。
- 验证状态：双卡/单卡编译通过（0 warning）；**尚未烧录到真机**（等待 72 h soak 结束），
  拨入推送、去重/重拨、黑名单/开关、SIM2 不误报与短信回归待验收。

## 2026-12-25 公开发布（fork，双卡 P0~P7a）

- 首次公开本 fork：以 `chenxuuu/sms_forwarding` @ `bf123a5` 为基线，MIT 署名保留；
  README 写明上游不支持多卡、本 fork 自行维护，并新增 `idf/docs/status-and-power.md`
  （项目现状 + 功耗/温度未实测说明与补测建议）。
- 发布树去掉了内部过程记录与测试中的个人数据（IMEI/ICCID/手机号/IP/SSID 等）。

## 2026-12-25（P7a，版本 20261225.*）

- 新增 `GET /health`（Basic 鉴权）：uptime、复位原因（文本+码）、持久化启动次数、
  版本、heap free/min/largest、关键任务栈高水位（`uxTaskGetSystemState` 单次快照）。
- 启动日志新增 `[HEALTH] boot_count/reset_reason/version/profile/heap_free`；
  每 30 分钟输出一条 `[HEALTH] heap free/min/largest | task ...`（由 sched 20s 循环驱动）。
- `sms_state` / `bootCount`：每次启动 +1，OTA/NVS 保留。
- 开启 `CONFIG_FREERTOS_USE_TRACE_FACILITY` 以支持任务快照。
- 新增 `tools/soak_poll.ps1`（默认 72h、60s，CSV 追加，REBOOT/POLL_FAIL 标记）。
- 文档：`idf/docs/dual-card.md`、build-flash/OTA 步骤、`/health` 与 soak 用法；
  双卡构建/flash、per-card 配置、PIN/标签/黑名单、Web `sim`、eSIM 分卡、自愈/RESET 与
  EN 无法断电的故障语义。
- 单卡 profile 仅新增接口/日志，既有行为、通知文案与烧录方式不变。

## 2026-12（P6，eSIM 分卡）

- `/esim`、`/esim/apdu` 支持 `sim=1|2`；eSIM 页卡1/卡2 选择、按卡 EID/Profile/切换/删除；
- eSIM 全局事务锁（递归、跨卡串行），Web/调度按“先事务锁再 slot modem_busy”；
- `euicc=false` 明确普通 SIM；切卡只重启目标槽；APDU 桥 `--sim`。

## 2026-12（P5，自愈/RESET/文案）

- netmon 严格分卡核对；通知事件携带 slot，双卡加 `[标签]/[卡N]`；
- LED 改为按卡汇总；
- 管理员 `RESET` 双卡逐卡硬复位后整机重启；单卡路径不变；
- 硬复位帮助文案说明 EN 可能无法断电、彻底无响应需手动断电。

## 2026-12（P4a/P4b，按卡配置与页面）

- `modem_cfg_t` / NVS `s1*`、`s2*`：标签、本机号、选网、APN、黑名单按卡；
- `/status.sims[]`、`/config.modems[]`；`/sendsms`、`/ping`、`/keepalive_http`、`/flight`、
  `/modem`、`/query`、`/at` 支持 `sim`；
- 定时任务 `tNsim`、推送模板 `{sim_slot}`/`{sim_label}`、通知标签；
- 双卡 Web UI/日志过滤；单卡隐藏新控件，保存字段保持旧版。

## 2026-12（P1–P3、M1、PIN）

- ML307A/ML307Y 兼容与保守 AT 补丁（CPIN 分类、重试上限、CNMA、IMEI、CGACT）；
- 双 UART/并行初始化、per-slot AT 实例/锁/URC、业务层 slot 贯穿；
- 长短信聚合健壮性（分段/总段数/重复段）；按槽 SIM PIN 自动解锁（日志/JSON 不回显）；
- 双卡静态内存裁剪（日志环/组装器/URC 队列）。

## 更早

- 早期 Arduino 版（`code/`）功能与分区/NVS 键保持兼容；IDF 版从 Arduino 布局原地升级。
- OTA 双槽/NVS 保持、模块化组件（core/modem/net/notify/forwarder/sched/web/ota/esim）。
