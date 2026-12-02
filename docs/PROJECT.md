> **说明**：本仓库是个人二次开发，基于 [LazyYoun/youn-ink-fourcolor-firmware](https://github.com/LazyYoun/youn-ink-fourcolor-firmware)（MIT 许可），
> 与 Zectrix（极趣实验室）官方无所属关系，不是官方固件。刷机有变砖风险，请先备份原始 Flash。

# 砚（Yan） — 四色墨水屏桌面终端

**砚**是一台放在桌面上的低功耗信息终端。它不是一个"显示日程的相框"，而是一套能在设备本地运行应用、可被远程指挥、刷坏了还能自己退回去的固件平台——日程只是它上面跑的第一个应用。

基于 `LazyYoun/youn-ink-fourcolor-firmware`（2bp 分支）二次开发，上游的显示驱动、Wi-Fi、配网、相册原样保留，我们插进去一层。

适用硬件：Zectrix NOTE4C，ESP32-S3 N16R8 + 4.2 英寸 400×300 黑白红黄四色屏（SSD2683）。

## 平台能力（与"某个应用"无关的部分）

| 层 | 说明 |
|---|---|
| **远程控制** | **局域网 HTTP 为主**：`/api/control` 切页面、跳日期、刷屏、休眠、读状态，6 位配对码鉴权；**BLE 为备用**：同语义命令，走 0xF004 状态 notify。两者共用同一个命令队列，蓝牙线程不碰 framebuffer |
| **固件更新** | Wi-Fi OTA 写备用槽，SHA256 校验，`/api/ota/*` 五个路由；`tools/ota_push.py` 一条命令推送 |
| **回滚保护** | OTA 后进入 `PENDING_VERIFY`，需"主循环心跳 + EPD 真实刷新脉冲"双信号才确认；白屏固件永远拿不到脉冲 → 重启自动退回旧槽 |
| **数据接口** | 局域网 HTTP 与原有传图服务共用一个 httpd，新增路由可直接挂 |
| **电源** | 关掉四个电源脚的上拉漏电（每脚约 70µA，深睡基线才 7µA） |

## 第一个应用：日程

| 能力 | 说明 |
|---|---|
| 日程存储 | `/spiffs/events.json`，cJSON 序列化，写入先落临时文件再替换，防掉电半截 |
| 三视图 | 日视图（日程卡片）/ 月视图（有日程日子打彩色标记）/ 详情（标题、地点、备注自动换行） |
| 四色语义 | 开庭=红，截止/提醒=黄，会议/普通=黑；选中项反白 |
| 本地查询 | 按日期筛选、未完成优先、全天事件排前、按时间升序 |
| 交互 | 上/下单击导航，BOOT 单击确认，BOOT 长按切视图；长按 BOOT 标记完成 |
| 局域网 API | `GET/POST/DELETE /api/events` |
| 数据同步 | `tools/push_schedule.py` 支持 JSON、ICS 导入，标题关键词自动判色 |

## 操作

| 视图 | 上 / 下 | BOOT 单击 | BOOT 长按 |
|---|---|---|---|
| 日视图 | 前一天 / 后一天 | 进入详情（无日程则进月历） | 进入月历 |
| 月视图 | 光标 ±7 天 | 选中日期并回到日视图 | 回到日视图 |
| 详情 | 上一条 / 下一条 | 标记完成 / 取消完成 | 返回日视图 |

开机默认停在**当天的日程列表**。双击上键仍可打开全局快速切换菜单，第一项就是「日程」。

## 编译与刷写

需要 ESP-IDF 6.0（上游 Demo 的构建环境）。

```bash
cd ref-firmware/firmware
idf.py set-target esp32s3
idf.py menuconfig     # 确认 ZECTRIX_EPD_PANEL_4COLOR_SSD2683
idf.py build
python -m esptool --chip esp32s3 --port COMx --baud 460800 write-flash 0x0 build/xxx.bin
```

**刷写前务必完整备份 16MB Flash**（`esptool read-flash 0x0 0x100000 backup.bin`）。合并镜像写 `0x0`，不要写 `0x20000`，也不要刷到黑白版 NOTE4。

也可以用官方网页工具：`https://zectrix.com/en/firmware-updater.html`（Chrome/Edge，写入地址 `0x0000`）。

## 推送日程

设备连上 Wi-Fi 后，在设置页开启局域网服务并记下 IP。

```bash
# 全量替换
python tools/push_schedule.py --host 192.168.1.50 push events.json

# 从日历 ICS 导入（LawCalendarApp 导出的 .ics 可直接用）
python tools/push_schedule.py --host 192.168.1.50 push --ics calendar.ics

# 单条新增
python tools/push_schedule.py --host 192.168.1.50 add --date 2026-11-30 \
    --time 09:30 --title "开庭" --category hearing --location "某某法院"

python tools/push_schedule.py --host 192.168.1.50 list
python tools/push_schedule.py --host 192.168.1.50 clear
```

`events.json` 示例：

```json
[
  {"id":"h-001","date":"2026-11-30","time":"09:30","title":"开庭·某某合同纠纷",
   "category":"hearing","location":"某某市中级法院","note":"带证据原件"},
  {"id":"d-001","date":"2026-12-05","title":"上诉状提交截止",
   "category":"deadline","note":"书记员处"}
]
```

`category`：`general` / `hearing` / `deadline` / `meeting` / `reminder`。留空或 `general` 时按标题关键词自动判断。

## 改动文件

新增：

- `firmware/main/common/schedule_storage.h/.cc` — 存储与 HTTP API
- `firmware/main/ui/renderers/rawdraw/schedule_renderer.h/.cc` — 三视图页面
- `firmware/main/common/ble_control.h/.cc` — BLE 远程控制命令层
- `firmware/main/common/ota_manager.h/.cc` — OTA + 回滚确认
- `tools/push_schedule.py` — 日程推送工具
- `tools/ble_control.py` — BLE 控制工具
- `tools/ota_push.py` — OTA 固件推送工具

修改：

- `firmware/main/CMakeLists.txt` — 注册新增源文件（日程 / BLE / OTA）
- `firmware/main/ui/rawdraw_ui_manager.h/.cc` — 新页面 ID、渲染器注册、快捷切换项
- `firmware/main/ui/renderers/rawdraw/ap_transfer_server.cc` — httpd 上限 12→24，挂载 `/api/events` + `/api/ota/*`
- `firmware/main/application.h/.cc` — 存储初始化、BLE 接通、OTA 心跳/渲染脉冲/睡前确认、数据变更回 UI 线程刷新
- `firmware/main/common/ble_gatt_service.cc` — 0xF004 状态通知特性、远程控制命令路由
- `firmware/main/common/bluetooth_manager.cc` — 广播间隔 20~40ms → 1~2s 省电

分支：`main`，基于 2bp 浅克隆，可 `git diff 2bp` 查看全部改动。

## 已知限制（务必先看）

1. **尚未完成真机验证**。ESP-IDF 6.0 环境已就绪，固件可正常编译出 `yan.bin`（3,257,584 B，占 OTA 槽 78.9%），但渲染、按键、OTA 与回滚链路都还没在实物上跑过。第一次上机请先完整备份 16 MB Flash。
2. **四色屏强制全刷**，一次刷新 10 秒以上；页面切换和翻日都会等刷新完成，不要连续快按。底层有 12 秒刷新节流。
3. **BOOT 双击转发函数已写但未在板级接线**——双击/单击在 iot_button 上会互相干扰，实际交互统一用单击 + 长按。
4. **RTC 闹钟唤醒没做**。PCF8563 的 `SetAlarm()` 现成，但上游 `EnterScheduledSleep()` 没有注册 GPIO5 的 EXT1 唤醒源，所以日程到点不会自动亮屏。要做的话补一行 `esp_sleep_enable_ext1_wakeup(1ULL << RTC_INT_GPIO, ESP_EXT1_WAKEUP_ANY_LOW)` 并在唤醒后重设闹钟。
5. **设备端不提供中文编辑**。日程由局域网 API 推送，这是三键 + 慢刷屏幕下的合理取舍。
6. ICS 导入目前只取 `DTSTART`，不处理 `RRULE` 重复规则和时区换算（按本地墙上时间解释）。

## 蓝牙远程控制（墨斗直接指挥屏幕）

接通了上游原本"有代码但从没启动"的 BLE 链路，把屏幕变成可被电脑实时控制的设备。
手机/电脑搜 `InkScreen` 连接后，可切页面、模拟按键、跳日期、刷屏、深睡，并读回状态。

### 架构（关键：跨线程）

BLE 回调跑在 Bluedroid 的 BTC task，**绝不能直接碰 framebuffer**：

```
电脑 --BLE写JSON--> 0xF002 --> ble_control::Enqueue() [BTC task, 只入队]
                                      |
                              FreeRTOS Queue (8 槽)
                                      |
UI 线程 Application::Run() --ble_control::Drain()--> SwitchPage / HandleInput / GoToDate
                                      |
                              0xF004 notify 回传 32 字节状态快照
```

### 命令集（写入 0xF002，JSON）

| 命令 | 例子 | 作用 |
|---|---|---|
| 切页面 | `{"cmd":"page","page":"schedule"}` | schedule/calendar/gallery/settings |
| 模拟按键 | `{"cmd":"key","key":"down"}` | up/down/boot/boot_long |
| 跳日期 | `{"cmd":"goto","date":"2026-11-30","view":"day"}` | view=day/month/detail |
| 刷屏 | `{"cmd":"refresh"}` | 请求重绘当前页 |
| 深睡 | `{"cmd":"sleep"}` | 停广播+深睡，BOOT 唤醒 |
| 查状态 | `{"cmd":"status"}` | 触发状态回传 |

### 电脑端工具

```bash
pip install bleak
python tools/ble_control.py scan                        # 扫描
python tools/ble_control.py status                      # 读状态
python tools/ble_control.py page schedule               # 切日程页
python tools/ble_control.py key down                    # 翻到下一天
python tools/ble_control.py goto 2026-11-30 --view day  # 跳日期
python tools/ble_control.py watch                       # 订阅状态通知
python tools/ble_control.py sleep                       # 深睡
```

### 省电处理

原厂广播间隔 20~40ms（约 1mA 底噪），已改到 **1000~2000ms**。远程控制是低频按需操作，
连接建立后控制器会自动停广播。

### 状态快照布局（0xF004，32 字节，little-endian）

`<2s B B B B B H B B B B B B I B B B 11s` = magic'BC' / version / last_status /
page_id / view_mode / year / month / day / events / battery / wifi / ble /
schedule_version / fw_major/minor/patch / reserved。

### 已知边界

- 深睡唤醒源只有 BOOT 键，BLE 唤醒未做（需 ext1 + PCF8563）。
- 广播间隔 1s，首次发现设备可能要等 1~2 秒。
- 命令执行延迟 ≤1s（受 UI 主循环 1Hz 限制）。
- 仍是 BLE 传统广播 + 1M PHY，5.0 的 2M PHY / 扩展广播未启用。

## OTA 固件更新与回滚（Wi-Fi）

新增 `common/ota_manager`，走 Wi-Fi HTTP（不是 BLE，BLE 带宽传不动 4MB 固件）。设计目标：**刷坏固件能自动退回，永不白屏变砖**。

### 安全设计
- **只写备用槽**：`esp_ota_get_next_update_partition()` 选 ota_0/ota_1 中非运行的一个，当前固件纹丝不动；`assets`（日程/照片）和 `nvs`（Wi-Fi 凭据）分区完全不碰
- **SHA256 校验**：推送端算、设备 commit 时再算一遍，不一致直接 `esp_ota_abort`，坏镜像进不了 boot 分区
- **双健康信号回滚确认**：新固件 OTA 后处于 `ESP_OTA_IMG_PENDING_VERIFY`，观察 15 秒。必须同时满足 ① 主循环心跳 ≥5 次 ② EPD 真实刷新 ≥1 次（挂在 `SetOnRefreshIdle`），才调用 `esp_ota_mark_app_valid_cancel_rollback()` 确认为 VALID。**刷错板型/渲染管线死导致白屏的固件没有刷新脉冲，不会被确认，下次重启 bootloader 自动回滚**
- **回滚可见**：Commit 时把目标槽写进 NVS，重启后若运行槽≠目标槽即判定发生回滚，日志 + `/api/ota/status` 的 `rollback_detected` 都会报出来

### HTTP API（挂在既有传图服务，端口 80）
| 路由 | 用途 |
|---|---|
| `GET /api/ota/status` | 查运行槽、镜像状态、OTA 会话进度、回滚标志 |
| `POST /api/ota/begin` | `{"size":N,"sha256":"<64位hex>"}` 开会话、选备用槽 |
| `POST /api/ota/data?offset=N` | 原始二进制分块，offset 必须严格连续 |
| `POST /api/ota/commit` | `{"reboot":true}` 校验+切 boot 分区+重启 |
| `POST /api/ota/abort` | 中止会话、释放 handle |

### 电脑端推送工具
```bash
python tools/ota_push.py --host 192.168.1.50 --check          # 看设备状态
python tools/ota_push.py --host 192.168.1.50 build/app.bin    # 推送+重启+自动验证
python tools/ota_push.py --host 192.168.1.50 --abort          # 中止
```
仅用 Python 标准库。上传分块 16KB，可用 `--chunk` 调。刷完自动等待重启，核对新槽在跑且没有回滚标志。

### 必须知道的白屏边界
1. **OTA 本身很难白屏变砖**：写备用槽 + 双信号确认 + 自动回滚，三层保护。真正会白屏的是**离线烧录刷错固件**（四色屏刷成黑白固件、16m 分区刷成 4m）——回滚救不了，只能重烧。第一次上机务必完整备份 16MB Flash。
2. **`CONFIG_BOOTLOADER_SKIP_VALIDATE_ALWAYS=y`**：上游开着，bootloader 不验镜像签名。它**不影响 otadata 回滚状态机**（回滚靠 PENDING_VERIFY/VALID 标记，不是签名校验），所以回滚仍有效；但 flash 损坏的镜像也会被尝试启动。若追求极致可靠，可关掉它（代价是启动变慢），但会连 `SKIP_VALIDATE_IN_DEEP_SLEEP` 一起关闭，需重新验证深睡启动时序——**在真机验证过深睡唤醒时序之前不要动这个配置**。
3. **深睡唤醒跳过 OTA 状态检查**：`SKIP_VALIDATE_IN_DEEP_SLEEP` 让深睡唤醒走快速路径，不做 PENDING_VERIFY→ABORTED 转换。所以回滚实际发生在 `esp_restart()` 这类正常复位（OTA 提交后的重启就是），睡前 `ConfirmBootNow` 会在健康时主动确认。这个组合对启动时序敏感，编译后要在真机上专门验证一次 OTA→重启→回滚链路。
4. **仍未上机验证**：固件已能编译出稳定产物，但 OTA 与回滚只做了 API 签名静态核对和独立代码审查。第一次真机 OTA 前请先用 `--check` 确认状态、并保留旧固件 bin 以便离线恢复。

## 后续可做

- 接 LawCalendarApp 的 CalDAV：写个导出器定时拉 ICS → 推送到设备
- 补 RTC 闹钟，开庭前 30 分钟自动唤醒（BLE 深睡唤醒也依赖它）
- 月视图局部快刷（上游目前四色强制全刷，需要改 `refresh_task_loop()` 的 `should_full` 判定）
- BLE 5.0 的 2M PHY / 扩展广播（要改 sdkconfig + 广播 API）
- 真机验证 OTA→重启→回滚全链路（重点测白屏固件能否被自动回滚）
