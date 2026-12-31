# 编译、烧录与调试

## 1. 环境

- ESP-IDF **v6.1.1**（`C:\esp\v6.1.1\esp-idf`）
- 工具链目录 `C:\Espressif\tools`，Python 虚拟环境 `C:\Espressif\tools\python\v6.1.1\venv`
- 目标芯片 **ESP32-C3**（SuperMini 板，4MB Flash，USB-Serial/JTAG 控制台）

若 `export.ps1` 因缺少 `esp-clangd` 之类可选工具而激活失败，可直接设置环境变量后调用 `idf.py`：

```powershell
chcp 65001 > $null
$env:PYTHONUTF8='1'
$env:IDF_PATH='C:\esp\v6.1.1\esp-idf'
$env:IDF_TOOLS_PATH='C:\Espressif\tools'
$env:IDF_PYTHON_ENV_PATH='C:\Espressif\tools\python\v6.1.1\venv'
$env:ESP_IDF_VERSION='6.1.1'            # 缺这个 idf_component_manager 会报错
$env:ESP_ROM_ELF_DIR='C:\Espressif\tools\esp-rom-elfs\20260528\'
$env:PATH='C:\Espressif\tools\python\v6.1.1\venv\Scripts;C:\Espressif\tools\ninja\1.12.1;' +
          'C:\Espressif\tools\cmake\4.0.3\bin;' +
          'C:\Espressif\tools\riscv32-esp-elf\esp-15.2.0_20251204\riscv32-esp-elf\bin;' +
          'C:\Espressif\tools\idf-exe\1.0.3;' + $env:PATH
idf.py --version                        # 期望输出 ESP-IDF v6.1.1
```

## 2. 编译

```powershell
cd idf
idf.py build                 # 单卡；首次会自动按 sdkconfig.defaults 生成 sdkconfig（esp32c3）
```

双卡 profile 用独立 build 目录和 sdkconfig，**两个 defaults 叠加**（不是二选一）：

```powershell
idf.py -B build-dual -DIDF_TARGET=esp32c3 `
  -DSDKCONFIG=sdkconfig.dual `
  -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.dual" build
```

- 修改 `sdkconfig.defaults*` 后必须删除对应的 `sdkconfig` / `sdkconfig.dual` 再编译，
  否则新默认值不会生效（P7a 的 `CONFIG_FREERTOS_USE_TRACE_FACILITY=y` 就是这种全局选项）。
- 产物：`idf/build/sms_forwarder.bin`（单卡）/ `idf/build-dual/sms_forwarder.bin`（双卡），
  当前约 1.62MB，app 槽 `0x1F0000`（约 1.94MB）。两个 profile 的分区表相同。
- 工程路径不能含中文（Arduino 版本同样的限制）；本仓库路径为纯 ASCII。
- 首次构建会从组件仓库拉取 `espressif/mdns`（版本记录在 `dependencies.lock`），
  需要能访问 `components.espressif.com`；离线环境会构建失败。
- 双卡页面/配置/RESET/eSIM/`/health` 等差异汇总见 [dual-card.md](dual-card.md)。

## 3. 烧录

```powershell
idf.py -p COM3 flash         # 按实际串口修改
```

分区表 `partitions.csv`（OTA 双槽；两 profile 共用）：

| 名称 | 类型 | 偏移 | 大小 |
|---|---|---|---|
| nvs | data/nvs | 0x9000 | 24KB |
| phy_init | data/phy | 0xF000 | 4KB |
| otadata | data/ota | 0x10000 | 8KB |
| app0 | app/ota_0 | 0x20000 | 0x1F0000 |
| app1 | app/ota_1 | 0x210000 | 0x1F0000 |

- 双卡：`idf.py -B build-dual -p COM3 flash`（沿用 build-dual 的配置）。
- 手动分段/merged 包偏移：bootloader `0x0`、partition-table `0x8000`、ota_data_initial `0x10000`、
  app `0x20000`。**不要用 merged bin 覆盖 `0x0`**（会把 `0x9000` 的 NVS 配置抹成 0xFF）。
- `ota_data_initial` 只在首次/救砖时写；正常 OTA 由 otadata 记录当前槽。

> ⚠️ **已经在用的设备升级，禁止烧 `*-merged.bin` 整片包**（不论新老分区布局）：
> merged 镜像从 `0x0` 写到 app 末尾，会用 `0xFF` 把 `0x9000` 的 NVS 分区一起覆盖，
> **WiFi 账号、钉钉/推送通道、SIM 标签/APN/本机号/来电通知、SIM PIN、黑名单、定时任务等全部丢失**。
> 设备重启后会进入「无 WiFi 账号 → 配网模式」（热点 `SMS-Forwarder-XXXX`），只能重新配网并逐项恢复配置。
> 正确做法：
> 1. 网页「固件升级」上传对应的 `sms_forwarder-{single,dual}-ota.bin`（不动 NVS，推荐）；
> 2. 或 `idf.py -p COMx flash`（只写 bootloader/分区表/app 与 `ota_data_initial`）；
> 3. 或 esptool 手动只写 `0x0`（bootloader）、`0x8000`（partition-table）、`0x20000`（app），跳过 `0x9000` NVS。
>
> merged 整片包只用于**全新芯片或准备清空配置**的场景（首次烧录原厂固件可用）。

### 3.1 OTA 上传

1. 网页「固件升级」上传 **app 镜像**（`sms_forwarder.bin`，不是 merged 包），文件内
   `esp_app_desc_t.project_name` 必须是 `sms_forwarder`；
2. 设备写另一个 app 槽 → 校验 → 重启；新固件联网稳定 45 秒后才确认，不确认会自动回滚；
3. OTA **不动 NVS**：WiFi、每卡 APN/选网/本机号/黑名单、SIM PIN、定时任务、eSIM 配置全部保留；
4. 可区分的包名（本地产出）：

```powershell
New-Item -ItemType Directory -Force idf/dist | Out-Null
Copy-Item idf/build/sms_forwarder.bin      idf/dist/sms_forwarder-single-ota.bin
Copy-Item idf/build-dual/sms_forwarder.bin idf/dist/sms_forwarder-dual-ota.bin
```

CI 发布同时包含单卡与双卡，按设备 profile 选 `sms_forwarder-single-ota.bin` 或 `sms_forwarder-dual-ota.bin`（网页「立即检查更新」会自动选对）。

## 4. 查看日志

```powershell
idf.py -p COM3 monitor
# 或使用仓库自带脚本（不会复位设备）
python tools/serial_capture.py COM3 60
```

> **供电**：长期挂机建议用独立 5V 电源。USB 供电时 PC 睡眠/重启会导致 USB 重新枚举，
> 芯片跟着复位（`复位原因: 11` 即 `ESP_RST_USB`），IP 也可能被 DHCP 重新分配。
>
> **重要坑位**：这块板子的控制台是芯片内置 USB-Serial/JTAG。用 pyserial/esptool 打开
> `COM3` 时 DTR/RTS 电平变化会让芯片复位（日志里 `复位原因: 11` 即 `ESP_RST_USB`）。
> 想观察设备“当前状态”或崩溃现场，请用 `tools/serial_capture.py`（打开后立即把 DTR/RTS 拉低），
> 或直接通过 `/log` 接口读取环形缓冲。

## 5. WiFi 配置（配网）

设备不可能在没网的时候打开 Web 页面，所以有两种给账号的方式，**优先用热点配网**：

### 5.1 热点配网（推荐，不需要编译环境）

| 步骤 | 说明 |
|---|---|
| 触发条件 | 启动时没有任何账号，或已保存的账号连续 20 次启动连不上（约 10 分钟，如路由器改密码）；路由器短暂重启不算 |
| 自动退出 | 配网是 AP+STA，STA 在后台持续重连：原 WiFi 恢复拿到 IP 后（启动满约 55 秒，等 OTA 确认窗口过去）自动重启回到正常模式，不用重新配网 |
| 热点 | `SMS-Forwarder-XXXX`，XXXX = MAC 后两字节，开放网络（无密码） |
| 页面 | <http://192.168.4.1/>，扫描附近 2.4G 网络并列出（按信号排序），也可手输 SSID |
| 保存后 | 写入 NVS namespace `sms_wifi`（键 `ssid` / `pass`），1.5 秒后自动重启入网 |
| 手机探测 | `/*` 通配把 `/generate_204`、`/hotspot-detect.html` 等 302 回首页，多数手机会自动弹出页面 |

实现：`components/net/src/wifi_portal.c`（`wifi_portal_start()`），AP+STA 模式，DHCP 服务由 esp_netif 提供。

### 5.2 编译期预置（适合批量烧录）

```powershell
idf.py menuconfig      # 短信转发器配置 → WiFi SSID / WiFi 密码
idf.py build flash
```

| 项 | 说明 |
|---|---|
| 配置符号 | `CONFIG_WIFI_SSID` / `CONFIG_WIFI_PASSWORD`（`main/Kconfig.projbuild`，默认空） |
| 读取优先级 | `wifi.c: load_credentials()` 先读 NVS，读不到才用 Kconfig |
| 持久化 | Kconfig 值在 `sdkconfig`（gitignore），**首次启动会写进 NVS**；配网写入的值也在 NVS，重启不丢 |
| 未配置时 | 不重启循环，直接进配网热点；串口同时打印热点名与 192.168.4.1 |

> 之所以把 Kconfig 默认值留空：真实 WiFi 密码不应该跟着仓库走。**删掉 sdkconfig 后要重新填**
> （或者干脆走热点配网，完全不用碰 sdkconfig）。

**踩过的坑**：早期 Kconfig 里的账号只在内存里用，从来不落盘。这种设备一旦 OTA 到 CI 构建的固件
（CI 没有 `CONFIG_WIFI_*`），NVS 里又没存过账号，重启后就是"未配置 WiFi"直接进配网模式，
看起来像配置全丢了（其实只是 WiFi）。现在 `load_credentials()` 第一次用到 Kconfig 值时就会
`wifi_save_credentials()` 写进 NVS，之后任何固件都能连上。

## 6. 内存与 TLS 调优（sdkconfig.defaults）

| 配置 | 作用 |
|---|---|
| `CONFIG_MBEDTLS_DYNAMIC_BUFFER=y` | TLS 缓冲按需分配，握手后释放 |
| `CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN=8192` | 容纳较长的服务器证书链 |
| `CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN=2048` | 出方向缓冲减小 |
| `CONFIG_ESP_WIFI_DYNAMIC_RX_BUFFER_NUM=16` 等 | 降低 WiFi 缓冲占用（省约 15KB） |

实测：空闲可用堆从 43KB 提升到 **55~68KB**，HTTPS 推送可正常握手。

## 6.1 mDNS 解析不到怎么办

1. 确认手机/电脑连的是**同一个 WiFi（同一二层网段）**——mDNS 是链路本地组播，不能跨路由；
2. 名字是 `sms-<MAC 后四位的十六进制>`，以串口日志 `设备名: sms-xxxx` 为准；
3. Windows 10 1703+ 自带 mDNS 解析，失败时先 `ipconfig /flushdns` 再试；
4. 仍不行就直接用 IP（启动邮件 / `/log` 里都有 `设备地址`）；
5. 想固定名字：`menuconfig` → `mDNS 设备名`，多设备时每台填不同的。

## 7. 本机实测记录（ESP32-C3 + ML307Y + 联通卡）

| 项目 | 结果 |
|---|---|
| 启动 / WiFi / NTP | 正常，IP 192.168.1.8，SNTP 同步成功 |
| 模组初始化 | `ML307Y`，`ML307Y-DL-MBRH0S01`，注册成功（`+CEREG: 0,1`） |
| 网页 | 48KB 页面完整返回，占位符全部替换 |
| 发送短信（中文 UCS2） | `+CMGS: N` 成功，约 3~5 秒 |
| 接收短信（自发自收） | 网络侧延迟不定（实测 30 秒~5 分钟），到达后 `+CMT` 解码出中文与时间戳 |
| 邮件通知 | SMTP 465 发送成功 |
| 推送通道 | TLS 握手成功、返回 HTTP 200；平台侧返回业务失败（反代/机器人 token 属外部配置问题） |
| PDU 解码 | 8 条真实 PDU（含 2 段长短信、DCS=0x18）全部正确 |
| 长短信合并 | 开发期用临时注入接口喂入两段 PDU，按顺序合并为完整文本并进入推送（该注入接口已移除，避免误触发真实通知） |
| 畸形 PDU | 校验时间戳/DCS/UDL 一致性后拒绝，不会再解出乱码并推送 |
| 事务期间收短信 | 在 `AT+CMGL` 事务进行中到达的短信，经 URC 队列仍被正确解析并转发 |
| 过夜运行 | 连续运行 10 小时，WiFi 掉线 9 次均自动重连；期间 DHCP 把 IP 从 .8 换成 .6 |
| 心跳（外网不可达） | 3 次告警后重连 WiFi、6 次后仅告警不重启，130 秒观察期内 0 次重启 |
| 系统通知 | 启动/心跳事件走「邮件 + 所有推送通道」，日志为 `开始多通道推送（N 个，系统通知）` |
| mDNS | 发布 `http://sms-9e3c.local/`；跨网段（本机在 192.168.31.x，设备在 192.168.1.x）无法解析，属链路本地限制 |
| HTTPS 自检 | `https://www.baidu.com` 200、`https://p.papapoi.com` 200、`https://api.telegram.org` 连接被重置（该网络不可达） |
| 配置保存 / 重启 | `/save` 落盘并回显；`/system?action=restart` 重启后自动重连、模组重新就绪 |
| 热点配网 | 清空 WiFi 账号后启动 → 热点 `SMS-Forwarder-9E3C` 起来、192.168.4.1 出页面、扫到 6 个邻居网络；POST `/save` 后重启，用 NVS 里的账号（含 `#` 的 SSID）连上并拿到原 IP |

## 8. 一个容易踩的 TLS 坑

早期实现照搬 Arduino 版本的“不校验证书”，在 `esp_http_client` 里用了
`.skip_cert_common_name_check = true`。这个选项在 esp-tls 中会**连带关闭 SNI**，
于是 Cloudflare 这类共享 IP 的站点直接握手失败（`ESP_ERR_HTTP_CONNECT`），
而普通站点（如百度）看起来一切正常。

结论：**用 `crt_bundle_attach = esp_crt_bundle_attach` 做正常校验，不要设置
`skip_cert_common_name_check`**，SNI 才会正常发送。若确实需要连自签名内网服务，
再单独评估（会牺牲 SNI）。

第二个坑是**入站记录缓冲太小**。`CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN` 曾为了省内存压到 4096，
结果 smtp.qq.com 把三张证书记录（DigiCert RSA4096 三级链，5489 字节）塞进**一个** TLS 记录发出来，
4096 装不下，握手直接失败。日志形如：

```
[邮件] TLS 握手失败 smtp.qq.com:465（tls=0x87 flags=0x0 可用堆 22 KB）
```

`tls=0x87` 就是 mbedTLS 的 `PSA_ERROR_NOT_SUPPORTED`（记录长度超限）。**不要误判成"协议版本不支持"**：
同一台服务器只开 TLS 1.2、用 `ECDHE-RSA-AES128-GCM-SHA256` 也能正常握手。

现在设为 **8192**。自查办法（电脑上就能看）：

```bash
# 证书链总大小；超过 IN_CONTENT_LEN 就会握手失败
echo | openssl s_client -connect smtp.qq.com:465 -showcerts 2>/dev/null | grep -c "BEGIN CERTIFICATE"
openssl s_client -connect smtp.qq.com:465 -tls1_2 -msg 2>&1 | grep "Certificate"
```

参考值：smtp.qq.com 5489 字节、www.baidu.com 4773 字节、常见反代 2~3KB。

## 9. 其它实测与坑

| 场景 | 结论 |
|---|---|
| 动态通道 | 加到 6 个 -> /config 返回 6；缩回 5 后多余 NVS 键被删除 |
| 路由数量 | 现在注册 34 个 URI（GET+POST），`max_uri_handlers` 设为 40；曾因写死 20 导致 /wifi、/system 404，注册失败会打日志 |
| 界面交互 | agent-browser 实测：查询信号结果落面板、飞行模式开关回显 已开启/已关闭、主题三态切换正确 |
| 保存表单 | 50 个通道的表单可能超过 16KB，请求体上限已放宽到 40KB |
| 长短信乱码 | 7bit+UDH 的分段消息解出 `¡Ñ§ΩΛ` 乱码：UDH 结束后要从第 **49** bit（7 个 septet）开始解，按 48 bit 会整体错位 1 bit。已修，用 4 段真实 PDU + 构造的 4 段 GSM7 / 3 段 UCS2 用例回归 |
| 短信被应答打断 | `+CMT` 与 PDU 之间夹了 `+CPIN: READY` 时旧逻辑会丢掉整条短信（长短信缺第 1 段）。现在等待期间不中断，5 秒 / 16 行才放弃 |
| 短信里的 emoji 变乱码 / 日志页白屏 | UCS2 里的非 BMP 字符（emoji）是 UTF-16 代理对，旧代码把两个 16 位单元各按普通码点编码，出来是 CESU-8（`ED B9 89`），既显示成 `������`，又因为不是合法 UTF-8 让 `/log` 的 JSON 解析失败、日志页直接空白。现在编解码都按代理对合并/拆分，落单的代理项替换成 U+FFFD |
| 短信突然收不到（连 URC 都没有） | ML307Y 在 `AT+CFUN=1` 之后约 8 秒、SIM 重新 `+CPIN: READY` 时会把 `+CNMI` 清回默认的 `0,0,0,0,0`，此后一条 `+CMT` 都不报。旧版 `rf_cycle()` 在 CFUN=1 后 2 秒就补发，正好被这次清零覆盖，设备从此「永久失聪」。现在 `rf_cycle()` 等 SIM READY 再多等 3 秒才配置，网络守护每轮用 `AT+CNMI?` 复核、发现被清就补发（日志：`短信直报配置被模组复位（+CNMI 不是 2,2），重新开启`）。排查同类问题先看一眼 `AT+CNMI?` |

## 10. 调试期关掉掉电检测（Brownout）

现象：串口反复打印 `Brownout detector was triggered` 然后重启，调试被打断。

4G 模组发射瞬间电流能冲到 2 A，USB 供电被拉低到 2.5 V 附近就会触发。
C3 默认阈值是 level 7（2.51 V，已是最低档），再往下没有可选项，只能在调试时关掉数字 BOD：

```
CONFIG_ESP_BROWNOUT_DET=n
```

已加在 `sdkconfig.defaults` 里（**发布固件前删掉**）。注意已有的 `sdkconfig` 不会自动跟随
defaults 变化，要么删掉 `sdkconfig` 重新生成，要么直接把里面的
`CONFIG_ESP_BROWNOUT_DET` 改成 `# CONFIG_ESP_BROWNOUT_DET is not set`。

两点限制：

- bootloader 还会打开**模拟 BOD**（`brownout_ll_ana_reset_enable(true)`，C3 ECO2 及以上固定行为），
  这个关不掉。真掉到 2.5 V 以下仍会**静默复位**，只是不再打印那条日志。
- 关掉后写 flash / OTA 期间掉压没有保护，可能写坏分区。调试完记得恢复。

顺带一提，频繁触发说明供电确实不够：换短一点的 USB 线、插到能给 1 A 以上的口，
或在模组供电脚并 1000 µF 以上的电容，比关检测更治本。
