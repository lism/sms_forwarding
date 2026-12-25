# 项目现状与功耗/温度说明（2026-12-25）

本文件如实记录当前版本（`20261225.*`，双卡改造 P0~P8）的验证状态，以及尚未做的功耗/温度测量。

## 1. 项目现状

- 本仓库是 [`chenxuuu/sms_forwarding`](https://github.com/chenxuuu/sms_forwarding) 的 **fork**（MIT，保留原始版权）。
  上游 README 明确写“多张实体卡同时待机（多卡控制）永远不会支持”，本 fork **自行维护**双 SIM 支持，
  不向上游提多卡 issue/PR；单卡 profile 仍为默认。
- 目标硬件：ESP32-C3（4 MB）+ 2×ML307A（「WiFi+双4G开发板 v1.0_261021」）。
  SIM1：UART0 / GPIO6(TX),7(RX) / EN=GPIO10；SIM2：UART1 / GPIO3(TX),4(RX) / EN=GPIO5；控制台保持 USB-Serial/JTAG。

### 已完成（代码 + 编译）
- P0 真机 AT 实测：ML307A CGACT 不支持（`+CME ERROR 100`，不重启）；`AT+CSMS=1` 可用；IMEI 用 `AT+CGSN=1`（15 位）；EN 高上电、运行中拉低/高阻不断电；`AT+CFUN=1,1` 掉线 1.2 s、恢复 5.2~5.8 s。
- 双卡端口表/`at_client` 实例/`modem_ctx`/quirks；ML307A 保守适配（CGACT 跳过、`+CPIN` 分类、CNMI/CMGF 重试上限、CGSN、EN 探活+CFUN 兜底、CSMS/CNMA）。
- 双卡并行初始化；`sms_assembler` 按 `(slot, ref, sender)` 分组；`[S1]/[S2]` 日志；CNMA 空闲确认；评审整改（IMEI 前缀、坏 PDU 仍确认、CMGS 不丢 URC、URC 锁、长短信池、netmon 顺序、dirty 降频等）。
- 双卡内存裁剪：日志环 100、长短信 12 段/4 组、URC 队列 6（仅双卡 profile）；运行堆约 47~54 KB。
- 每槽 SIM PIN 自动解锁（NVS `s1pin/s2pin`，日志/页面不回显）。
- 每卡配置（APN/选网/本机号/标签/黑名单；NVS `s1*/s2*`；旧配置回退到卡 2）；Web `/status sims[]`、分卡操作、定时任务 `tNsim`、`{sim_slot}/{sim_label}`、双卡 UI/I18N。
- eSIM 分卡：`/esim?sim=1|2`、全局事务锁、页面选卡、普通 SIM 提示非 eUICC、`tools/esim_bridge.py --sim`。
- 自愈分卡、双卡 `RESET`、硬复位=EN 序列 + `AT+CFUN=1,1` 的语义文案。
- `GET /health`、启动/30 分钟 `[HEALTH]` 日志、`boot_count`、`tools/soak_poll.ps1`。
- P8 来电通知（代码已合入、编译通过、**尚未烧录真机验证**）：`at_client` 识别 `RING`/`+CLCC`（被叫振铃，第 6 字段号码）/`NO CARRIER`，同振铃周期去重 + 90 s 超时；经 forwarder → `notify_call` 推送（默认 `[标签] 来电：号码（仅通知，不接听）`，不发送 `ATA`/`ATH`）；每卡开关 `s1call`/`s2call`（默认开）、复用黑名单；顺带修 N1 日志卡前缀、N4 `sms_cfg_fail_count` 清零、`/save` 标签 UTF-8 校验。

### 已在真机验证（双卡 profile，2026-12-25）
- IDF v6.1.1 单/双 profile 编译 0 warning。
- 单卡收信：普通/中文/emoji、7 段长短信乱序收齐合并、连收 10 条；CNMA 零失败；DingTalk HTTPS 推送成功，双卡正文带用户 label 前缀。
- 双卡在位：SIM1 联通卡（本地注册）+ SIM2 eUICC（漫游注册）；200/200 次并发 AT 无失败；缺卡/飞行模式/单卡硬复位互不影响；卡 1 模拟脱网 1 级自愈恢复，卡 2 不受影响。
- 每卡 APN（`AT+CGDCONT?` 分别 `3GNET`/`cmnet`）、黑名单真拦（不推送、仍回 CNMA）、`/sendsms?sim=1` 回发、任务 `sim=2` 重启保留。
- eSIM 分卡：卡 2 读到 EID 与 Profile 列表，卡 1 提示非 eUICC；并发第二个 eSIM 操作返回“正忙”。
- OTA：1.63 MB 镜像约 6.7 s 写入，app0→app1→app0 双向切换成功，配置/标签/PIN 全部保留。
- 启动/运行堆：free 47~54 KB，`/health` largest 19~22 KB，`heap_min` 启动瞬时低点约 11.8~14.9 KB。

### 进行中 / 尚未验证
- **72 h soak**：2026-12-25 15:08 起每 60 s 采 `/health` 写 CSV；72 h 结果尚未出。
- 两张均可收发短信卡的真并发双收、相同发送者+相同 concat ref 跨卡隔离、100 条交替压力。
- 管理员 `RESET` 的双卡复位链路（需 admin 号码 + 发 `RESET`）。
- 5 轮失败告警/恢复通知文案；eSIM 启用/切换/删除（实机只有一条已启用 Profile，未动）；APDU 桥 `--sim 2` 真机。
- 单卡 profile 上板回归（编译与静态核对已过，未单独烧录）。
- P8 来电通知上板验收：SIM1 拨入一次 DingTalk 通知（带标签）、振铃去重/挂断重拨、不接听、黑名单/开关、SIM2 不误报、短信回归；电源/功耗项同下文。
- 已知小项：长短信池在极端双卡并发下仍共享 4 组（N1/N4/label UTF-8 已在 P8 代码中修复，随 P8 一起待上板验证）。

## 2. 功耗与温度（当前：**未测量**）

测试环境**没有示波器、电流表或热像仪**，所以下列数据均未实测：

| 项目 | 当前状态 |
|---|---|
| 空闲电流 | 未测 |
| 注册/搜网峰值 | 未测 |
| 双模组同时发射峰值 / 5 V 掉压 | 未测 |
| 板卡/模组温度 | 未测（ESP32-C3 内部温度传感器本 fork 暂未启用打印） |

已知的间接事实：
- 两颗 ML307A 同板、各自 DC-DC；EN 高电平是上电必要条件，冷启动到 AT OK 2.5~2.6 s；运行中 EN 无法断电。
- 在办公室 WiFi + USB 5 V 供电下，双卡注册、收信、DingTalk 推送、OTA 期间未出现掉电重启（`sdkconfig.defaults` 默认关闭 BOD，**不能**当作掉压已排除的证据）。

后续补测建议：
1. **USB 电流表**（串联 5V 轨，十几元）或可调电源：记录 idle、注册、单卡 TX、双卡同时 TX 的电流峰值与 5V 跌落；若低于 ~4.5 V，加大电容/换 5V/2A 独立电源后再测。
2. 复测时可临时打开 `CONFIG_ESP_BROWNOUT_DET` 作为低成本掉压指示（仅诊断）。
3. 温度：ESP32-C3 内部温度传感器（可加周期打印）或红外测温枪测 MCU/模组表面；长时间双卡收发后记录。

在该项补测前，不建议把“双卡同时高频发射”作为长期依赖场景。
