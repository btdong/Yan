# NOTE4C 日程固件 — 可运行性评估与 Coding 计划

> 评估时间：2026-11-29　分支：`schedule-calendar`　底座：`LazyYoun/youn-ink-fourcolor-firmware : 2bp`
> 本机状态：**无 ESP-IDF、无实物屏幕**。所有结论基于静态证据，不是编译或上机结果。

---

## 一、结论先行

**"能不能跑"要拆成三层，答案不一样：**

| 层次 | 判定 | 依据 |
|---|---|---|
| 上游底座（别人的代码） | **大概率能跑** | 同源固件已被 Wiki 社区页收录（NOTE4C 四色 v6.6.3.1），附真机截图；README 给出 `ESP-IDF v6.0` 编译命令 |
| 我们改的分支（4 个提交、约 1800 行增量） | **无法证明能跑** | 本机无工具链，从未编译；仅完成静态核对 + 一轮独立审查 |
| 硬件相关能力（BLE/OTA/NFC 唤醒） | **必须上机才知道** | 依赖 Bluedroid 初始化、GATT 时序、SSD2683 强刷时序，静态无法证明 |

**一句话**：底座站在别人的验证之上，我们这层还没落地。当前最高优先级**不是写新功能，是把编译跑通**——没有这一步，后面所有工作都是在猜。

**另有一个必须先确认的隐患**：我们 clone 的 `LazyYoun : 2bp` 与 Wiki 收录验证的 `shiqizhenyes : 2bp-community` **不是同一个分支**。底座来源不一致，意味着"上游能跑"这个前提对我们要打个折。

---

## 二、证据：逐项核对结果

### 2.1 环境事实

| 项目 | 实测结果 |
|---|---|
| `idf.py` | 不存在 |
| `xtensa-esp32s3-elf-gcc` | 不存在 |
| `~/esp`、`C:/Espressif`、`~/.espressif` | 均不存在 |
| `sdkconfig` | 未生成（需 `idf.py` 生成） |
| Python | 3.13.14（系统还有 3.10，装有 PyMuPDF/openpyxl） |
| 网络 | `dl.espressif.com` 302、`github.com` 200、`gitee.com` 200 —— **可安装** |
| 目标 IDF 版本 | **v6.0**（上游 README:128 `source ~/Documents/esp/v6.0/esp-idf/export.sh`） |
| 依赖声明 | 组件普遍 `>=5.0`，最高 `>=5.3`，**没有一处 pin 6.0** |

### 2.2 静态核对通过项（我们新增代码）

| 核对项 | 结果 | 证据 |
|---|---|---|
| 新增源文件进编译列表 | 4/4 齐全 | `schedule_storage.cc`、`ble_control.cc`、`ota_manager.cc`、`schedule_renderer.cc` 各命中 1 次 |
| `SetOnRefreshIdle` 符号存在 | 通过 | `boards/zectrix-s3-epaper-4.2/custom_lcd_display.h:81`（成员 `on_refresh_idle_` 在 :165） |
| `GetStatusBarData` 与字段 | 通过 | `rawdraw_ui_manager.h:231`；`RawDrawStatusBarData` 定义在 :87，含 `battery_level`/`wifi_connected` |
| `WifiManager::IsConnected` | 通过 | `78__esp-wifi-connect/include/wifi_manager.h:76` |
| `display` 空指针 | 安全 | `application.cc:141` 已判空并 return，`lcd` 不会为空 |
| `ota_manager::Init` 时序 | 合理 | `application.cc:175`，在 display 就绪后、UI 刷新发生前 |
| BLE 失败是否阻塞启动 | 不阻塞 | `application.cc:165-169` 仅告警，继续启动 |
| JSON 内存释放 | 正确 | `schedule_storage.cc:160-169 / 293-299` 先取指针再 `cJSON_Delete`，用完 `free` |
| 编译依赖 | 齐全 | `REQUIRES` 已含 `app_update`、`esp_partition`、`esp_https_ota`、`mbedtls`、`json`、`esp_http_server`、`esp_timer`、`bt` |

### 2.3 前次结论的订正

> **`photo_storage.cc:267-273` 不存在 use-after-free。** 上一轮我判断此处 `free()` 后仍使用返回值，逐行核对后确认代码正确：先判空、再 `fputs`、再 `free`、再 `cJSON_Delete`。此条**从缺陷清单中撤销**。
> 教训：静态审查的结论也要复核，不能顺着印象叠加。

### 2.4 五个最可能的编译失败点（按概率排序）

| # | 风险 | 说明 | 处置 |
|---|---|---|---|
| 1 | **Bluedroid 未显式开启** | `sdkconfig.defaults.esp32s3:37-38` 只有 `CONFIG_BT_ENABLED=y` + `CONFIG_BTDM_CTRL_MODE_BLE_ONLY=y`，**没有 `CONFIG_BT_BLUEDROID_ENABLED`**。若 IDF 6.0 默认落到 NimBLE，`esp_ble_gatts_*` 全部未定义 | 显式补上 Bluedroid 开关 |
| 2 | **mbedtls 版本分支** | 代码按 `MBEDTLS_VERSION_MAJOR` 条件编译区分 `_ret` 后缀。IDF 6.0 若带 mbedtls 4.x，需确认两个分支函数名 | 编译报错即修 |
| 3 | **`httpd_uri_t` 聚合初始化** | C++ 下按字段顺序初始化，IDF 6.0 若增删字段会错位（不一定报错，可能静默错乱） | 改为逐字段赋值 |
| 4 | **IDF 6.0 组件拆分** | IDF 6.0 把 `driver` 拆成 `esp_driver_gpio` 等；`REQUIRES driver` 可能失效 | 按报错补细粒度组件 |
| 5 | **`std::atomic` 与 printf 变参** | 已全部改 `.load()`，但复查一遍有无遗漏 | 编译警告即可暴露 |

### 2.5 必须上机才能验证的项

- BLE 广播能否被手机/电脑搜到（`InkScreen`）
- `0xF004` notify 在 MTU 协商后的实际投递
- OTA 写槽 + 重启 + 故意坏镜像能否自动回滚
- 四色屏三视图渲染、长按事件、12s 节流下的交互手感
- NFC 场检测（GPIO7）电平与 ext1 唤醒
- 深睡唤醒后的 OTA 状态检查（`SKIP_VALIDATE_IN_DEEP_SLEEP` 影响）

---

## 三、模块优先级

判断标准只有一条：**这个模块出问题，是"跑不起来"、"悄悄毁数据"，还是"功能不全"。** 顺序按此排。

### P0 — 阻断"能跑"的证明（必须先做）

| 模块 | 现状 | 动作 |
|---|---|---|
| **编译环境** | 完全缺失 | 装 IDF v6.0 + 工具链，`idf.py set-target esp32s3` |
| **首次编译** | 从未执行 | 跑通 `idf.py build`，产出 `build/*.bin` |
| **编译错误收敛** | 未知数量 | 按报错逐个修，优先 2.4 的五个高危点 |
| **底座对齐** | `LazyYoun:2bp` ≠ Wiki 验证的 `shiqizhenyes:2bp-community` | 比对两分支差异，决定是否 rebase 到社区验证版 |

### P1 — 数据安全（会静默毁数据，比跑不起来更阴险）

| 模块 | 证据 | 风险 | 动作 |
|---|---|---|---|
| **SPIFFS 挂载策略** | `photo_storage.cc:337` `format_if_mount_failed = true` | 一次挂载失败就格式化 8MB 分区，**照片和日程一起无声清空**，调用方只打一行日志 | 改 `false`；失败时进入只读降级 + 状态栏告警，把格式化变成显式用户操作 |
| **NVS 满盘处理** | `main.cc:60-66` `nvs_flash_erase()` | NVS 16KB 写满即全盘擦除，**Wi-Fi 凭据与所有设置一起消失** | 保留擦除但先备份关键 key；或改分区表扩 NVS |
| **日程写入原子性** | `schedule_storage.cc` 已用 tmp + rename | 已有保护，但缺 CRC / schema 版本 | 补 CRC 校验与版本字段，坏文件不覆盖好文件 |

### P2 — 核心功能残缺（决定这块屏"能不能当日程牌"）

| 模块 | 证据 | 后果 | 动作 |
|---|---|---|---|
| **休眠判定** | `application.cc:624-626` `CanEnterSleepMode()` 直接 `return false` | 整套 `SleepManager`（light sleep / 忙闲判定）是死代码 | 实现真实判定，或删掉死代码改成明确的定时休眠策略 |
| **定时唤醒** | 深睡只留 BOOT 键唤醒，PCF8563 闹钟接口没人接 | **睡下去就再也醒不来**，早上不会自己亮屏 —— 日程牌的核心体验缺失 | 接 RTC 闹钟 → ext1 唤醒，这是 P2 里最值钱的一项 |
| **按键宏命名** | `config.h:23/24/27` `TODO_UP_BUTTON_GPIO` 等 | 不影响运行，但说明硬件确认流程没走完 | 确认 GPIO 后改成正式命名 |
| **天气模块** | `weather_api.cc:379` 有定义，**全仓库零调用** | 天气页能翻卡片但永远无数据 | 二选一：接线，或从页面里摘掉 |

### P3 — 我们新增模块的真机验证

| 模块 | 验证点 |
|---|---|
| 日程渲染 | 三视图排版、四色语义、中文换行、选中反白 |
| 日程存储 | HTTP CRUD、掉电不丢、坏文件不覆盖 |
| BLE 控制 | 广播可发现、命令执行、状态 notify、跨任务无崩溃 |
| OTA 回滚 | 正常升级成功；坏镜像自动回滚；回滚标志可读 |

### P4 — 优化（有闲再做，不要提前）

- BLE 5.0 的 2M PHY / 扩展广播（控制命令量小，收益有限）
- 四色屏局部快刷研究（上游强制全刷，10s 起步）
- 固件瘦身：砍 LVGL、死协议层、12 个未编译页面

---

## 四、分阶段计划

### 阶段 0：环境与首次编译（目标：拿到第一个 .bin）

1. 安装 ESP-IDF v6.0（`dl.espressif.com` 可达），或改用 Gitee 镜像加速
2. `idf.py set-target esp32s3` → 确认 `sdkconfig` 生成
3. 显式补 `CONFIG_BT_BLUEDROID_ENABLED=y` 到 `sdkconfig.defaults.esp32s3`
4. `idf.py build`，收集全部报错

**验收**：`build/` 下产出 `*.bin`，或拿到一份完整报错清单。
**产出**：编译日志 + 报错分类表。

### 阶段 1：编译错误收敛

1. 按 2.4 的高危点优先修（Bluedroid → mbedtls → httpd 初始化 → 组件拆分 → atomic）
2. 每修一批重编一次，记录"改了什么 → 消掉哪类错"
3. 区分**我们的错**与**上游的错**：上游错不擅自大改，先记录

**验收**：`idf.py build` 零错误。警告单独统计。
**产出**：可编译分支 + 错误修复记录。

### 阶段 2：底座对齐决策

1. 拉 `shiqizhenyes : 2bp-community`，与我们 `2bp` 做 diff
2. 判断差异是否涉及 EPD 驱动、分辨率、颜色映射
3. 决定：rebase 到社区验证版 / 保持现状但补齐关键 patch

**验收**：书面结论 + 差异清单。**这一步不做，后面所有上机验证都可能验证错底座。**

### 阶段 3：上机冒烟（机子到手后第一件事）

1. **先备份 16MB Flash**（`esptool.py read_flash 0 0x1000000 backup.bin`）—— 所有白屏事故的解药
2. 刷入，确认能开机、能出图、按键有响应
3. 跑日程三视图、翻页、详情
4. 连 BLE，跑 `ble_control.py status`
5. 记一份"现象 vs 预期"对照表

**验收**：三视图正常 + BLE 能读回状态。任一项失败，退回阶段 1/2 定位。

### 阶段 4：数据安全三修（P1）

1. `format_if_mount_failed` 改 `false` + 只读降级 + 状态栏告警
2. NVS 擦除前备份关键 key
3. 日程文件补 CRC + schema 版本

**验收**：人为制造 SPIFFS 挂载失败（刷坏分区表备份镜像测试），数据仍在、界面告警、不自动格式化。

### 阶段 5：休眠与唤醒（P2，日程牌的关键）

1. 实现 `CanEnterSleepMode` 真实判定
2. 接 PCF8563 闹钟 → `esp_sleep_enable_ext1_wakeup`，实现"早上自动亮屏"
3. 验证深睡唤醒后 OTA 状态检查行为（`SKIP_VALIDATE_IN_DEEP_SLEEP`）
4. 顺带验证 NFC 场检测（GPIO7）能否作为"碰一碰唤醒"

**验收**：设一个 3 分钟后的闹钟，设备自动唤醒并刷新 → 记录实测电流。

### 阶段 6：OTA 回滚终极验收

1. 正常 OTA 一次，确认升到新槽、未回滚
2. 故意刷一个坏镜像（改坏启动早期代码），确认自动回滚到旧槽
3. 读 `/api/ota/status` 和日志里的 `rollback_detected`
4. 记录一次完整 OTA 耗时

**验收**：坏镜像 100% 能回滚。**这条不过，OTA 不许对日常使用开放。**

---

## 五、风险登记

| 风险 | 影响 | 缓解 |
|---|---|---|
| IDF 6.0 与上游代码不兼容 | 可能几十个编译错误 | 阶段 0 尽早暴露；必要时降级到 5.3（但丢失社区验证） |
| 底座分支不一致 | 上机现象与 Wiki 不符 | 阶段 2 强制对齐 |
| 四色屏强刷 10s + 12s 节流 | 交互手感差，翻页像卡死 | 合并刷新、减少全刷次数；不接受"连按"式操作 |
| 深睡唤醒跳过 OTA 检查 | 坏固件可能靠深睡逃逸回滚 | 阶段 5 专门验证，不通过就把睡前确认当成硬门槛 |
| 无 UPS，编译机曾有时钟异常 | 构建产物时间戳错乱、证书校验失败 | 编译前校正系统时间 |

---

## 六、待决策项

**已决定（2026-11-29）：**

- ✅ **保留 A/B 双 OTA 槽，放弃离线语音 TTS。** 分区表不动，不合并社区的 `245fbd2c` / TTS 部分。理由：回滚是保命能力。
- ✅ **暂不接天气**（详见 HANDOFF.md D3）。注意边界：天气「显示」不占分区，只有「语音播报」吃 3MB。
- ✅ **底座不必 rebase。** 已确认 `LazyYoun:2bp` 就是 Wiki 点名的「Demo 参考固件」，官方定位就是二次开发底座；`2bp-community` 同源、领先 30 个提交、落后 0，按需 cherry-pick 即可。

**仍待定：**

1. **BLE 5.0 2M PHY 要不要做？** 我建议不做——控制命令几十字节，1M 完全够。
2. **编译环境何时继续？** 已装好源码 340MB + 工具链 + Python 环境，只差 17 个子模块（4/21）。下次从「去掉 `--depth 1` 重拉子模块」继续。

---

## 附：本次评估的判定边界

- 未编译、未上机、未做任何运行时验证。
- "静态核对通过"只代表**符号存在、签名形似、接线齐全**，不等于能编译通过，更不等于能运行。
- 唯一可执行的真实测试是 `tools/` 下三个 Python 工具的语法与结构布局验证（已通过）。
