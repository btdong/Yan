> **说明**：本仓库是个人二次开发，基于 [LazyYoun/youn-ink-fourcolor-firmware](https://github.com/LazyYoun/youn-ink-fourcolor-firmware)（MIT 许可），
> 与 Zectrix（极趣实验室）官方无所属关系，不是官方固件。刷机有变砖风险，请先完整备份原始 Flash。

# 砚（Yan） — 四色墨水屏桌面终端

**砚**是一台放在桌面上的低功耗信息终端。它不是一个「显示日程的相框」，而是一套**能在设备本地运行应用、可被远程指挥、刷坏了还能自己退回去**的固件平台——日程只是它上面跑的第一个应用。

上游 `youn-ink-fourcolor-firmware` 的显示驱动、Wi-Fi 配网、AP 传图、RawDraw 渲染全部原样保留，我们插进去一层：日程数据层、远程控制层、OTA 与回滚保护。改动可 `git diff 2bp` 逐行核对，上游代码几乎没有被改写。

**硬件**：Zectrix NOTE4C — ESP32-S3 N16R8（16 MB Flash / 8 MB PSRAM）、4.2 英寸 400×300 黑白红黄四色屏（SSD2683，2bpp）、PCF8563 RTC、三物理键。

---

## 为什么做这个

原厂固件是一套「AI 助手 + 相册 + 天气」的展示型系统。对桌面设备来说，问题不在功能少，而在三件事：

1. **没有一件每天真正要用的东西**。相册看三天就腻了，日程是唯一能让人每天抬头看一次的内容。
2. **无法被外部指挥**。想换个页面、跳个日期，只能走到跟前按键。
3. **没有失败退路**。刷错固件就是白屏，四色屏刷成黑白固件直接报废，只能拆机重烧。

砚就是针对这三点补的。

---

## 平台能力

与「某个应用」无关、换任何应用都成立的那部分。

| 层 | 实现 |
|---|---|
| **远程控制** | **局域网 HTTP 为主**：`/api/control` 切页面、跳日期、刷屏、休眠、读状态，6 位配对码鉴权（仅 AP 模式下发放）；**BLE 为备用**：同语义 JSON 命令走 0xF002，状态由 0xF004 notify 回传。两条通道共用同一个命令队列，蓝牙线程绝不触碰 framebuffer |
| **固件更新** | Wi-Fi OTA 写备用槽，SHA256 校验，`/api/ota/*` 五个路由，`tools/ota_push.py` 一条命令完成推送 → 重启 → 验证 |
| **回滚保护** | OTA 后进入 `PENDING_VERIFY`，必须同时拿到「主循环心跳 ≥5 次」**且**「EPD 真实刷新脉冲 ≥1 次」两个信号才确认为 VALID。白屏固件永远产生不了刷新脉冲，下次复位 bootloader 自动退回旧槽 |
| **数据接口** | 新增路由直接挂到既有传图服务的 httpd 上（上限 12→24），不额外起服务 |
| **电源** | 关掉四个电源脚的上拉（每脚约 70 µA，而深睡基线才 7 µA——原厂配置的漏电是基线的十倍） |
| **中文字库** | 内置 GB2312 全集 6763 字（16px / 24px 双字重，1bpp），另挂 14213 字扩展字库覆盖 CJK 基本区其余字形，字体链自动回退 |

---

## 第一个应用：日程

| 能力 | 说明 |
|---|---|
| 存储 | `/spiffs/events.json`，cJSON 序列化，写入先落临时文件再原子替换，防掉电半截 |
| 三视图 | 日视图（日程卡片列表）/ 月视图（有日程的日子打彩色标记）/ 详情（标题、地点、备注自动换行） |
| 四色语义 | 开庭=红，截止与提醒=黄，会议与普通=黑；选中项反白 |
| 查询 | 按日期筛选、未完成优先、全天事件排最前、同日内按时间升序 |
| 交互 | 上/下单击导航，BOOT 单击确认，BOOT 长按切视图；详情页长按标记完成 |
| 局域网 API | `GET / POST / DELETE /api/events`、`/api/events/summary` |
| 数据同步 | `tools/push_schedule.py` 支持 JSON 与 ICS 导入，标题关键词自动判定颜色 |

### 操作

| 视图 | 上 / 下 | BOOT 单击 | BOOT 长按 |
|---|---|---|---|
| 日视图 | 前一天 / 后一天 | 进入详情（无日程则进月历） | 进入月历 |
| 月视图 | 光标 ±7 天 | 选中日期并回到日视图 | 回到日视图 |
| 详情 | 上一条 / 下一条 | 标记完成 / 取消完成 | 返回日视图 |

开机默认停在**当天的日程列表**。双击上键仍可打开全局快速切换菜单，第一项就是「日程」。

---

## 中文字库

墨水屏没有抗锯齿，1bpp 位图字体是唯一选择——这也意味着每个字都要占固件空间。

| 字体 | 字号 | 覆盖 | 链接后体积 |
|---|---|---|---|
| `SourceHanSansSC_Regular_slim` | 16px / 1bpp | GB2312 6763 字 + ASCII + 中文标点 + 天气/货币/箭头/数学符号，共 6905 字符 | 325 KB |
| `SourceHanSansSC_Medium_slim` | 24px / 1bpp | 同上 | 548 KB |
| `SourceHanSansSC_Ext16` | 16px / 1bpp | CJK 基本区中 GB2312 未收录的 **14213 字** | 约 700 KB |

GB2312 制定于 1980 年，6763 个汉字日常够用，但人名地名的生僻字（堃、玥、珺、喆、昇、镕…）全在扩展区。`Ext16` 补的就是这个缺口，通过 `lv_font_t::fallback` 链挂到正文字重后面：主字库命中就用主字库，缺字才落到扩展库。

上游的 `rawdraw.cc` 原本是单字体查询（它手工预设了 `resolved_font`，绕过了 LVGL 自带的 fallback 机制），这里改成沿链查找，`DrawText` 与 `MeasureTextWidth` 两处同步修改，保证换行与省略号的宽度计算和实际渲染一致。

---

## 编译与刷写

需要 **ESP-IDF 6.0**（上游 Demo 的构建环境）。Windows 下必须在 PowerShell 里跑，Git Bash 会被 MSys 路径检测拒绝。

```powershell
. C:\esp\esp-idf\export.ps1
$env:IDF_SKIP_CHECK_SUBMODULES = "1"
cd firmware
idf.py -DIDF_TARGET=esp32s3 build
```

用 `-DIDF_TARGET` 而不是 `set-target`，避开交互式确认。

产物 `build/yan.bin`，当前 **3,257,584 B**，OTA 槽 4,128,768 B，占用 **78.9%**，余量约 871 KB。`tools/` 里的脚本除 `ble_control.py` 需要 `bleak` 外均只用标准库。

**刷写前务必完整备份 16 MB Flash**：

```bash
python -m esptool --chip esp32s3 --port COMx read-flash 0x0 0x1000000 backup.bin
python -m esptool --chip esp32s3 --port COMx --baud 460800 write-flash 0x0 build/yan.bin
```

合并镜像写 `0x0`，不要写 `0x20000`，更不要刷到黑白版 NOTE4。

---

## 推送日程

设备连上 Wi-Fi 后在设置页开启局域网服务，记下 IP。

```bash
# 全量替换
python tools/push_schedule.py --host 192.168.1.50 push events.json

# 从日历 ICS 导入
python tools/push_schedule.py --host 192.168.1.50 push --ics calendar.ics

# 单条新增
python tools/push_schedule.py --host 192.168.1.50 add --date 2026-11-30 \
    --time 09:30 --title "开庭" --category hearing --location "某某市中级人民法院"

python tools/push_schedule.py --host 192.168.1.50 list
python tools/push_schedule.py --host 192.168.1.50 clear
```

`events.json` 示例：

```json
[
  {"id":"h-001","date":"2026-11-30","time":"09:30","title":"开庭·某某合同纠纷",
   "category":"hearing","location":"某某市中级人民法院","note":"带证据原件"},
  {"id":"d-001","date":"2026-12-05","title":"上诉状提交截止",
   "category":"deadline","note":"书记员处"}
]
```

`category` 取 `general` / `hearing` / `deadline` / `meeting` / `reminder`。留空或 `general` 时按标题关键词自动判断。

---

## 远程控制

### HTTP（主通道）

```bash
python tools/http_control.py --host 192.168.1.50 status
python tools/http_control.py --host 192.168.1.50 page schedule
python tools/http_control.py --host 192.168.1.50 key down
python tools/http_control.py --host 192.168.1.50 goto 2026-11-30 --view day
python tools/http_control.py --host 192.168.1.50 refresh
python tools/http_control.py --host 192.168.1.50 sleep
```

鉴权走 6 位配对码（存 NVS `yanctl`，仅 AP 模式下通过 `/api/pair` 发放），请求头带 token。`/api/control?cmd=help` 列出全部命令。

### BLE（备用通道）

手机或电脑搜 `InkScreen` 连接后写入 JSON：

```json
{"cmd":"page","page":"schedule"}
{"cmd":"key","key":"down"}
{"cmd":"goto","date":"2026-11-30","view":"day"}
{"cmd":"refresh"}
{"cmd":"sleep"}
{"cmd":"status"}
```

```bash
pip install bleak
python tools/ble_control.py status
python tools/ble_control.py goto 2026-11-30 --view day
python tools/ble_control.py watch      # 订阅 0xF004 状态通知
```

**跨线程是这里唯一的设计约束**：BLE 回调跑在 Bluedroid 的 BTC task 上，绝不能直接操作 framebuffer。所有命令入 FreeRTOS 队列（8 槽），由 UI 线程在 `Application::Run()` 里 `Drain()` 执行。状态快照 32 字节 little-endian，格式见 `common/ble_control.h`。

原厂广播间隔 20~40 ms（约 1 mA 底噪），已改到 1000~2000 ms。远程控制是低频按需操作，连接建立后控制器自动停广播。

---

## OTA 与回滚

走 Wi-Fi HTTP——BLE 带宽传不动 3 MB 固件。

### HTTP 接口（挂在既有 httpd，端口 80）

| 路由 | 用途 |
|---|---|
| `GET /api/ota/status` | 运行槽、镜像状态、会话进度、回滚标志 |
| `POST /api/ota/begin` | `{"size":N,"sha256":"<64 位 hex>"}` 开会话、选备用槽 |
| `POST /api/ota/data?offset=N` | 原始二进制分块，offset 必须严格连续 |
| `POST /api/ota/commit` | `{"reboot":true}` 校验 + 切 boot 分区 + 重启 |
| `POST /api/ota/abort` | 中止会话、释放 handle |

```bash
python tools/ota_push.py --host 192.168.1.50 --check          # 看设备状态
python tools/ota_push.py --host 192.168.1.50 build/yan.bin    # 推送 + 重启 + 自动验证
python tools/ota_push.py --host 192.168.1.50 --abort
```

### 三道保护

1. **只写备用槽**。`esp_ota_get_next_update_partition()` 选非运行槽，当前固件纹丝不动，`assets`（日程/照片）与 `nvs`（Wi-Fi 凭据）完全不动。
2. **SHA256 双向校验**。推送端算一次，设备 commit 时再算一次，不一致直接 `esp_ota_abort`，坏镜像进不了 boot 分区。
3. **双信号回滚确认**。心跳与 EPD 刷新脉冲缺一不可——渲染管线死了但主循环还在跑的固件，拿不到脉冲，不会被确认。

Commit 时把目标槽写进 NVS，重启后若运行槽≠目标槽即判定发生回滚，日志和 `/api/ota/status` 都会报出来。

### 白屏边界

- **OTA 本身很难变砖**：写备用槽 + 双信号 + 自动回滚，三层保护。
- **真正会白屏的是离线烧录刷错固件**（四色屏刷黑白固件、16 MB 分区刷 4 MB），回滚救不了，只能重烧。所以第一次上机必须备份 16 MB。
- 上游开着 `CONFIG_BOOTLOADER_SKIP_VALIDATE_ALWAYS=y`。它**不影响 otadata 回滚状态机**（回滚靠 PENDING_VERIFY / VALID 标记，不是签名校验），但 flash 损坏的镜像也会被尝试启动。要极致可靠可以关掉，代价是启动变慢，且会连 `SKIP_VALIDATE_IN_DEEP_SLEEP` 一起关闭，需重新验证深睡启动时序。

---

## 改动清单

**新增**

- `firmware/main/common/schedule_storage.h/.cc` — SPIFFS + cJSON 存储、`/api/events` CRUD
- `firmware/main/ui/renderers/rawdraw/schedule_renderer.h/.cc` — 日 / 月 / 详情三视图
- `firmware/main/common/ble_control.h/.cc` — 跨任务命令队列
- `firmware/main/common/http_control.h/.cc` — `/api/control`、`/api/pair`
- `firmware/main/common/ota_manager.h/.cc` — OTA 会话 + 回滚确认
- `firmware/main/components/78__xiaozhi-fonts/src/SourceHanSansSC_Ext16.c` — 14213 字扩展字库
- `tools/push_schedule.py`、`tools/http_control.py`、`tools/ble_control.py`、`tools/ota_push.py`

**修改**

- `firmware/main/CMakeLists.txt` — 注册新增源文件
- `firmware/main/ui/rawdraw_ui_manager.h/.cc` — 新页面 ID、渲染器注册、快捷切换项
- `firmware/main/ui/renderers/rawdraw/ap_transfer_server.cc` — httpd 上限 12→24，挂载 `/api/events`、`/api/control`、`/api/ota/*`
- `firmware/main/application.h/.cc` — 存储初始化、BLE 接通、OTA 心跳与渲染脉冲、数据变更回 UI 线程
- `firmware/main/common/ble_gatt_service.cc` — 0xF004 状态通知、远程命令路由
- `firmware/main/common/bluetooth_manager.cc` — 广播间隔 20~40 ms → 1~2 s
- `firmware/main/rawdraw/rawdraw.cc` — 文本绘制改为沿 fallback 链查找字形
- `firmware/main/boards/zectrix-s3-epaper-4.2/board_power_bsp.cc` — 关闭四个电源脚上拉
- `sdkconfig.defaults.esp32s3` — 显式打开 BLE 4.2 特性（IDF 6.0 中与 5.0 互斥，默认配置会把 `esp_ble_gap_*` 编译掉）
- `CMakeLists.txt` — `project(xiaozhi)` → `project(yan)`，产物改名 `yan.bin`

---

## 已知限制

1. **四色屏强制全刷**，一次 10 秒以上，底层有 12 秒刷新节流。页面切换和翻日都会等刷新完成，不要连续快按。局部快刷需要改 `refresh_task_loop()` 的 `should_full` 判定。
2. **RTC 闹钟唤醒还没接**。PCF8563 的 `SetAlarm()` 现成，但上游 `EnterScheduledSleep()` 没有注册 GPIO5 的 EXT1 唤醒源，日程到点不会自动亮屏。补 `esp_sleep_enable_ext1_wakeup(1ULL << RTC_INT_GPIO, ESP_EXT1_WAKEUP_ANY_LOW)` 并在唤醒后重设闹钟即可。
3. **深睡唤醒跳过 OTA 状态检查**。`SKIP_VALIDATE_IN_DEEP_SLEEP` 让深睡唤醒走快速路径，不做 PENDING_VERIFY→ABORTED 转换。回滚实际发生在 `esp_restart()` 这类正常复位，睡前 `ConfirmBootNow` 会在健康时主动确认。这个组合对启动时序敏感，真机上要专门跑一次 OTA→重启→回滚。
4. **设备端不提供中文编辑**。日程靠局域网 API 推送，这是三键 + 慢刷屏下的合理取舍。
5. **ICS 导入只取 `DTSTART`**，不处理 `RRULE` 重复规则和时区换算，按本地墙上时间解释。
6. **BLE 仍是传统广播 + 1M PHY**。5.0 的 2M PHY 与扩展广播未启用——IDF 6.0 里 4.2 与 5.0 特性互斥，启用 5.0 会失去 `esp_ble_gap_*` 兼容层。
7. **字体余量偏紧**。OTA 槽已占 78.9%，剩余 871 KB。24px 那套只有 GB2312，生僻字在详情页标题里会回退到 16px 的 `Ext16`（字形略小）。要根治需要把字体移出固件、走 assets 分区 + `esp_mmap_assets` 映射。

---

## 后续方向

最终目标不是一块屏，而是**一套服务端带三台异构墨水屏**：

| 设备 | 规格 | 现状 |
|---|---|---|
| 砚（NOTE4C） | ESP32-S3，400×300 四色，2bpp | 本仓库 |
| 小纸 Pico | 4.7 英寸，684×1216，16 灰阶，需 ESP-IDF v6.1 | 独立项目 |
| Kindle PW3 | Android App（law-calendar 2.6） | 独立项目 |

服务端不重造，复用已经在跑的通道：Radicale 继续做日程真相源，VPS 上加一个 ICS → `events.json` 的转换器，设备只拉 JSON 并比对 8 字节摘要，摘要没变就不刷新、不亮屏。设计细节见 [`docs/SERVER-DESIGN.md`](docs/SERVER-DESIGN.md)，功耗预算与深睡时序见 [`docs/HANDOFF.md`](docs/HANDOFF.md)。

近期可做：

- 补 RTC 闹钟，开庭前 30 分钟自动唤醒
- 月视图局部快刷
- 真机跑通 OTA → 重启 → 回滚全链路（重点验证白屏固件能否被自动回滚）
- 字体移出固件，换回 871 KB 余量

---

## 上游与许可

上游项目：[LazyYoun/youn-ink-fourcolor-firmware](https://github.com/LazyYoun/youn-ink-fourcolor-firmware)，基线提交 `8907e59`（分支 `2bp`），MIT 双许可。显示驱动、Wi-Fi 管理、AP 配图页、RawDraw 渲染框架、`esp_lvgl_port` 集成均来自上游，本仓库只在其上增补。

本仓库同样以 MIT 许可发布。**这不是官方固件**，与 Zectrix 无所属关系，刷写风险自负。
