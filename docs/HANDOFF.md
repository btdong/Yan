# 交接文档 — 砚（Yan）

> 写给接手的 agent 或开发者。**本文件第一原则：明确区分"已验证"和"只是核对过"，不要把静态核对当成能跑。**
> 最后更新：2026-11-29

---

## 一、这个项目是什么

给 **极趣实验室 Zectrix NOTE4C**（4.2 寸四色 BWRY 墨水屏，ESP32-S3）做的日程看板固件。在社区开源固件基础上二次开发，让这块屏**本地运行日程程序**——日程存在设备 SPIFFS 里，固件自己按日期查询、排序、排版、渲染，断网也能翻页；同时提供 BLE 远程控制和 Wi-Fi OTA。

**用途场景**：律师桌面日程牌，开庭红、截止黄、普通黑，早上扫一眼就知道当天安排。

---

## 一之补、关键设计决策（已定，勿反复）

| 编号 | 决策 | 日期 | 理由 |
|---|---|---|---|
| **D1** | **保留 A/B 双 OTA 槽，放弃离线语音 TTS** | 2026-11-29 | 回滚是保命能力；离线播报是锦上添花 |
| **D2** | 不合并社区固件的单槽分区方案 | 2026-11-29 | 与 D1 互斥，二者抢同一块 4MB |
| **D3** | 暂不接天气功能 | 2026-11-29 | 用户明确不需要 |

**D1 的具体后果（照此执行）**

- 分区表**保持不动**：`ota_0` 3.94MB + `ota_1` 3.94MB + `assets` 8MB（`partitions/v2/16m.csv` 已是此布局）
- **不合并** `245fbd2c`（社区把 voice_data 还给照片——前提是他们已是单槽方案）
- **不合并** `ef7b8c2e` 中的 `weather_speaker.*`、`lingtts_*` 分区与相关 `idf_component` 依赖（TTS 正是那 3MB 的来源）
- **允许合并**（纯底层、不占分区）：
  - `f9a9e942` 深睡漏电：电源脚禁用内部上拉（注释实测 **~70µA/脚**）+ 面板断电前 park MOSI/SCK + 深睡后跳过白屏刷新 + `CONFIG_PM_ENABLE=y`
  - `de096c80` RTC 时间与耗电诊断：PCF8563 存 UTC + VL 标志检查 + RC 时钟漂移补偿 + `power_diag`（用于定时唤醒的精度与耗电评估）

**一个容易混淆的边界**：天气「显示」和天气「播报」是两件事。

| | 组成 | 代价 |
|---|---|---|
| 天气显示 | `qweather_client` + `ink_weather_data` + `weather_prefs` | **不占分区**，只占固件槽几百 KB |
| 天气播报 | `weather_speaker` + `lingtts_model` 2MB + `lingtts_fe` 1MB | **3MB 分区** ← 这才是与回滚冲突的部分 |

按 D3 暂不接。若将来只想要"屏上显示今天天气"，**不必为此放弃回滚**。

**如果将来反悔改成单槽**：不能只改 CSV——`ota_manager` 的回滚能力建立在「双槽 + otadata 状态机」上，改单槽等于整套 OTA 作废，必须同步重写。

---

## 一之三、设计复核：Wi-Fi 做 OTA + BLE 做控制，成立吗？（2026-12-01）

**结论：思路成立，但"用蓝牙控制"这句话必须先纠正——它不是"随时可指挥"，而是"设备醒着的时候才能指挥"。**

### 为什么

深睡时 Wi-Fi 和蓝牙**射频一起断电**（见 §七 的官方原文）。所以任何"远程控制"都只能发生在设备醒着的窗口里。这不是选 Wi-Fi 还是选 BLE 的问题，是物理事实：

| 想达到的效果 | 代价 | 可持续性 |
|---|---|---|
| 随时能连上（保持 BLE 连接或广播） | light sleep 约 230 µA、常广播约 1 mA | 续航从**数月**掉到**数天** |
| 深睡 + 按需唤醒 | 7 µA | **数月**，但必须先按一下键或等定时唤醒 |

选后者。所以 BLE 控制的真实定位是**近场控制台**：按键唤醒 → 开 30~60 秒可连接窗口 → 下命令 → 到点自动关。

### 这个分工其实是对的，理由不是"分工"而是"离线可用"

- **Wi-Fi = 数据面**：日程同步、OTA。理由充分——3.1 MB 固件走 BLE 要自己写分包/重传/校验，现实数分钟且容易断；走 HTTP 十几秒，`esp_https_ota` 和服务端都已现成。
- **BLE = 近场控制台**：不需要 IP、不需要路由器、不需要 mDNS，**Wi-Fi 挂了、换了网、在外面都能用**。命令只有几十字节，1M PHY 绰绰有余。

### 但有三个洞必须补

**① 蓝牙现在开机就无条件启用，且一直广播**

`application.cc:164` 无条件 `bluetooth_manager::Init() && Enable()`。后果：每次深睡唤醒（包括"早上自动刷日程"这种纯离线场景）都要付一次 BT 协议栈初始化，然后一直广播到下次睡着——**这段时间完全是在为"可能有人来连"付电费**。
应改为**按需启动**：默认关，长按 BOOT 或收到指令后开 30~60 秒窗口，超时自动关。

**② 没有任何认证**

BLE 命令通道（`ble_control`）和 HTTP API 都是裸的：任何人在蓝牙范围内连上就能让它休眠、反复刷屏（每次 25 秒）、切页面。HTTP 侧是上游遗留问题，BLE 侧是我们加的。
至少要一个 NVS 里存的 6 位配对码，BLE 命令与 HTTP 请求都带上。

**③ 别把"蓝牙控制"当代替方案写进使用说明**

否则用户（包括未来的我）会预期"随时能连"，然后反复遇到"连不上"。**必须写明：先按键唤醒，再连。**

### 追加：如果控制改走 Wi-Fi？（2026-12-01，用户提出）

**前提变了结论就变**：这是一台**桌面设备**，不是随身设备。位置固定、Wi-Fi 天天在、人就在旁边。于是 BLE 唯一的优势"无需基础设施"不成立；而 BLE 只有 10 米，远程根本用不上，近程按键更快。**所以 BLE 控制对这台设备是纯冗余。**

**但换射频解决不了真问题**：卡人的不是射频，是"睡着了谁都叫不醒"。Wi-Fi 控制同样只能在醒着的窗口——换射频只是换了个连不上的理由。

**桌面设备的正解：插电就不睡。**（`emini-home` 的选择：*On a cable Home never sleeps.*）

| 供电 | 策略 | 控制可用性 |
|---|---|---|
| **插电**（桌面常态） | 不深睡，Wi-Fi 保持连接（modem sleep 约 18 mA，插电无所谓） | **HTTP 随时可用、零延迟**，刷新也快 |
| 电池 | 深睡 + RTC 唤醒 + 按键 | 不可用——此时它是"被动显示牌"，本也不需要 |

这一步把"唤醒窗口"问题从架构里删掉，比换射频有用得多。

**砍掉 BLE 的实测账**（`xtensa-esp32s3-elf-size -t`，链接前归档上限）：

| 项 | 体积 |
|---|---|
| Bluedroid 主机 `libbt.a` | text **399,722 B** |
| 控制器 `libbtdm_app.a`（S3） | text **270,019 B** |
| 我们自己写的 BLE 层 | **1,425 行**（4 对文件） |
| RAM | bss 约 11 KB + 栈 + 堆 |

合计约 **600~650 KB flash**——占 3.1 MB 固件的两成，吃掉 0.84 MB 余量的七成多；顺带消除 BLE 4.2/5.0 互斥那个配置坑。

**改动面很小**：除 BLE 自身 4 对文件外，只有 `application.cc` 两处调用、`main/CMakeLists.txt` 的 `bt` 依赖、`sdkconfig.defaults.esp32s3` 的 BT 开关；`schedule_renderer.h` 里那处只是注释。

**代价**：失去上游那个从未工作过的 BLE 图片推送（`Init()` 零调用，本来就是死的）。
**要补**：① IP 发现（先做静态 IP + 设置页显示，零风险；mDNS 需要 vendor 整个组件）；② HTTP 控制 API（把 `ble_control` 的命令集搬过去）；③ 认证 token（无论留不留 BLE 都要做）。

**顺序建议**：先加 `/api/control` + token（不论 BLE 留不留都要），上机验证"插电不睡"，最后再决定砍不砍 BT。

### ✅ 已实现：局域网控制面（2026-12-01，提交见 git log）

新增 `main/common/http_control.h/.cc`，挂在既有的 httpd 上，**与 BLE 共用同一个命令队列**（`ble_control::Enqueue` → UI 线程 `Drain()`），所以两套入口语义完全一致，不存在"BLE 能做的 HTTP 做不了"。

| 路由 | 作用 |
|---|---|
| `GET /api/control?token=XXXXXX&cmd=status` | 返回页面/日期/日程数/电量/Wi-Fi/固件版本（同步，不等主循环） |
| `GET /api/control?token=XXXXXX&cmd=help` | 命令清单 |
| `POST /api/control` | body 为 JSON 命令，等价于 BLE 的 `0xF002` |
| `GET /api/pair` | **仅 AP 模式**返回 6 位配对码；LAN 模式 403 |

- 认证：6 位配对码，首次开机 `esp_random()` 生成存 NVS（namespace `yanctl`），开机日志打印一次；可用 `X-Control-Token` 头或 `?token=` 传。
- 体积代价：**+5,072 B**（`3,252,512` → `3,257,584`），占用 78.9%。
- 配套工具 `tools/http_control.py`（纯标准库）：`status / pair / page / key / goto / refresh / sleep`，配对码存 `~/.yan-token`。已用本地假服务器做过端到端测试（8 项断言全过）。
- **已知信任边界**：AP 模式的 `/api/pair` 只要连上热点就能取码，而热点密码是上游硬编码 `12345678`。即"物理近场"而非密码学。LAN（STA）模式必须手工填一次。

### 一句话

核心价值不在射频选型，在**"设备自己会醒"**——RTC 闹钟唤醒 + 本地数据渲染，占了这块屏 80% 的用处；射频是剩下的 20%。这三条改完，这套分工才真正站得住。

---

## 一之四、省电模型：唤醒的成本到底在哪（2026-12-01）

用户提问："深睡唤醒要重走 bootloader，是不是更耗电？能不能醒来只做 Wi-Fi 握手、没新信息就不刷屏？"

**结论：方向对，但真正的成本不是"醒"，是"醒着的时候刷了那一次屏"。而现在我们的固件每次唤醒都必然全刷——这是一个必须改的缺陷。**

### 硬限制：深睡必然冷启动

深睡会**清空 RAM 与 PSRAM**，所以每次唤醒都从 bootloader 重新开始、重新初始化。不存在"只做一次 Wi-Fi 握手"这种轻量操作——只能优化"初始化多快、连多久"。

### 现状：唤醒后必然触发 25 秒全刷

两处代码决定了这一点：

1. `custom_lcd_display.cc` 初始化里无条件 `EPD_Init(); EPD_Clear();` —— **上电就把屏幕清了**，等于主动要求重画。
2. `prev_buffer` 在 PSRAM，深睡即丢 → `prev_buffer_synced=false` → `should_full=true` → 强制全刷（`:614`）。

所以"内容没变就别刷"这个机制在**同一次开机内**有效（`stat_skip_nodiff` 计数存在），但**跨深睡完全失效**。这是电池续航的主要杀手。

（顺带一条好消息：上游已经把"每分钟刷时钟"关了 —— `kEnableMinuteClockRefresh = false`，注释写明"keeps the panel busy for 10s+"。所以状态栏不会每分钟触发全刷。）

### 成本估算（非实测，量级用）

| 事件 | 估算单次耗电 |
|---|---|
| 深睡（每天） | 约 0.17 mAh |
| 醒来 + 连 Wi-Fi + 问一句 + 立刻睡（**不刷屏**） | 约 0.11 mAh |
| 同上 + 一次整屏刷新（25 s） | 约 1.25 mAh（**刷新占九成**） |

按 2000 mAh、可用 80% 粗算：

| 策略 | 每天耗电 | 续航 |
|---|---|---|
| 每 30 分钟醒一次、每次都刷 | 约 65 mAh | **不足一个月** |
| 每 30 分钟醒一次、只查不刷 | 约 5.3 mAh | 约 10 个月 |
| **每天定点醒 4 次、只在内容变化时刷** | 约 3 mAh | **一年以上** |

**结论：刷屏次数是唯一量级级别的杠杆；"用什么方式醒"是次要的。**

### 正确形状（三层）

1. **插电 → 不深睡**（桌面常态，emini-home 同款结论），控制与刷新都随时可用。
2. **电池 → 定点唤醒**（如 07:00 / 12:00 / 18:00 / 23:00），醒后只问一句"内容版本变了吗"。
3. **内容没变 → 不刷屏、直接睡**（这是省电的核心，也是现在缺的）。

### 第三步的正确做法：服务器驱动，不是设备猜（2026-12-01 修订）

初版方案是"设备在 RTC 内存里存上一帧哈希，醒来比对"。**这个思路是错的层级**——它让设备去猜"我屏上是什么"，而真正的真相在服务器：服务器知道日程有没有更新、设备该显示哪一页。

**改为"签到式状态协调"**：

1. 设备醒来 → 连 Wi-Fi → `POST /api/checkin`，报上自己的状态（设备 ID、当前页面/日期、固件版本、电量、上次绘制是否成功）。
2. 服务器决定：**要不要重画**、画哪一页哪一天、**下次什么时候再来**（`next_wake_s`）、要不要**保持活跃**（`stay_awake_s`）。
3. 设备若收到"不画"→ **完全不初始化屏幕、不碰面板电源，直接睡**；收到"画"→ 这时才 `EPD_Init()`，渲染、刷新，再 `POST /api/ack` 告知结果。
4. 服务器记录每台设备"最后成功绘制的摘要"，据此判断下次要不要画。

**三个好处**：

- 设备端**零持久状态**（除凭据与本地缓存），不会有"设备以为画了、其实没画"的漂移。
- **绕开了跳过 `EPD_Clear()` 的风险**：不画的时候根本不进显示初始化，面板一次都不碰，不需要"初始化了但不清屏"这种别扭操作。
- 顺带解决唤醒频率：`next_wake_s` 由服务器给——"今晚没变化，明早 07:00 再来"只需一次回包，比设备自己定死轮询省得多。

**电子墨水是双稳态的**，断电后画面自己保留，这是整套方案成立的物理前提。

**保底措施（必须做）**：① 服务器不可达时**默认不画**（保留旧画面），等下个周期重试；② 设定**周期性强制重刷**（如每 3 天一次）"洗"掉残影；③ 按键唤醒时无条件按当前数据重画，给用户一个确定的交互。

**唯一需要真机确认的点**：完全不初始化面板、跨多次深睡后，画面是否稳定、下一次 `EPD_Init()` 是否仍能正常接管。这条必须在实物上跑几轮。



## 一之五、签到协议草案（服务器驱动刷新）

目标：设备**只在自己该画的时候**才付 25 秒刷新的代价；唤醒间隔由服务器决定。

### `POST /api/checkin`（设备 → 服务器）

```json
{
  "device": "A0B1C2D3E4F5",
  "fw": "0.1.0",
  "battery": 87,
  "page": "schedule",
  "date": "2026-12-01",
  "last_paint_ok": true,
  "reason": "timer"
}
```

### 响应（服务器 → 设备）

```json
{
  "paint": true,
  "page": "schedule",
  "date": "2026-12-01",
  "view": "day",
  "digest": "9f2c1a",
  "next_wake_s": 21600,
  "stay_awake_s": 0,
  "force_full": false
}
```

`paint:false` 时设备**不初始化显示、直接睡**。`next_wake_s` 决定 RTC 定时器多久后叫醒它。`stay_awake_s>0` 表示保持活跃接收后续指令（对应"服务器说要活跃就不再深睡"）。

### `POST /api/ack`（设备 → 服务器，绘制后回报）

```json
{"device":"A0B1C2D3E4F5","digest":"9f2c1a","ok":true}
```

服务器把它记成该设备"屏上现在是什么"。下次 `checkin` 若摘要相同且无强制刷新，回 `paint:false`。

### 设备端要做的（按顺序）

1. 按唤醒原因分流：按键 → 无条件画；定时 → 走签到。
2. 解析 `paint:false`：**不进显示初始化**，直接 `esp_deep_sleep_start()`。
3. 用 `next_wake_s` 设 RTC 定时器，替代写死的 30 分钟。
4. 绘制后回 ACK（失败也回 `ok:false`，让服务器知道没画成）。
5. 离线兜底：连不上 → 不画，按默认间隔重试。

### 服务端要什么

一个小服务（PC 或 NAS 上跑 Python 即可），持有：日程数据、每台设备的 `last_digest`、下次唤醒建议。可把 `tools/push_schedule.py` 扩成这个服务，或另写 `yan_server.py`。

**设备仍保留本地缓存与渲染能力**，断网时照旧能翻页——服务器只负责"什么时候值得画"。

> **完整设计见 `SERVER-DESIGN.md`**（v0.1 草案）。要点：三台设备共用一套服务端，靠**能力模型 + 适配层**隔离差异；`delivery: events|image` 决定设备自己渲染还是收位图；签到间隔由服务端下发，随时可调不必重刷固件。

---

## 二、代码位置与仓库状态

```
C:/yan/
├── ref-firmware/          # git 仓库，ESP-IDF 工程在 ref-firmware/firmware/
├── tools/                 # 电脑端工具（纯 Python 标准库 + bleak）
├── PLAN.md                # 可运行性评估与分阶段编码计划
├── SPACE-AUDIT.md         # 固件空间审计（哪些占用可以回收）
├── SERVER-DESIGN.md       # 服务端设计（三台设备共用）
└── HANDOFF.md             # 本文件
```

**分支**：`main`（基于上游 `2bp`）。2026-12-01 由 `schedule-calendar` 改名——项目名也从 `eink-calendar` 改为 **砚（Yan）**，因为日程只是第一个应用，底下还有远程控制、OTA 回滚、电源管理这些与"日历"无关的能力。

**提交历史**（从旧到新）：

| 提交 | 内容 |
|---|---|
| `2cf69b7` | 日程应用主体：存储 + 三视图渲染 + 局域网 CRUD + 推送工具 |
| `a4f20fa` | 修日程存储：`Load()` 失败时中止写入（否则读失败会清空日程） |
| `4312784` | BLE 远程控制通道：命令队列 + `0xF004` 状态 notify + 降广播间隔 |
| `4639d67` | Wi-Fi OTA + 双信号回滚确认 |
| `917d261` | 关掉四个电源脚的上拉漏电（每脚约 70µA） |
| `0e8bcc6` | 归档设计文档与 PC 端工具（`docs/`、`tools/`）进仓库 |
| `0106b33` | 文档与工作副本重新同步（修漂移） |
| `36e2ad4` | 记录远端分支布局与文档漂移坑 |
| `ca95c46` | 项目改名 砚（Yan） |

**远端配置（2026-11-30 已建立）**

| remote | 地址 | 用途 |
|---|---|---|
| `origin` | `ghproxy.net` 镜像的 `LazyYoun/...` | **只读**，拉上游用，不可推 |
| `github` | `ssh://git@ssh.github.com:443/btdong/deng.git` | **私有仓库，可推** |

> 仓库名 `btdong/deng` 是临时用的（用户已有仓库）。建议在 GitHub Settings 里改成 **`yan`**，改名后远端地址自动跳转，本地 remote 无需改动。

推送命令（必须带密钥，且走 443 端口）：
```bash
export GIT_SSH_COMMAND="ssh -i $HOME/.ssh/id_ed25519_github -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null"
git push github main
```

**远端三个分支（别找错地方）**

| 分支 | 内容 | 什么时候看 |
|---|---|---|
| `master` | = `main` 最新提交 | **GitHub 首页默认打开这个**，看这里 |
| `main` | 我们的开发分支，主推目标 | 开发时 |
| `2bp` | 纯上游基线，`docs/` 里**没有** PLAN/HANDOFF | 只用来 diff 上游 |

> 踩过一次：在 GitHub 上翻 `2bp` 分支的 `docs/`，只看到上游的 `LAN_PHOTO_PUSH_API.md`，误以为文档没推上去。实际是分支选错。
> `master` 是用 `git push github main:master` 建的影子分支，仅为了让仓库首页能直接展示内容（原来默认分支 `master` 不存在，首页是空的）。
> **待办**：在 GitHub Settings → Default branch 改成 `main` 之后，可以 `git push github --delete master` 去掉这个影子分支，只剩 `main` + `2bp` 两个。

**两个必须知道的坑：**
1. **本地 git 有全局改写 `github.com → ghfast.top/github.com`**（为下载子模块配的）。ghfast 只代理下载，**push 必然失败**。所以推代码必须走 SSH（`ssh://` 不受 https 改写影响），不能走 https。
2. **浅克隆不能推**。`git clone --depth 1` 的仓库推上去会报 `remote unpack failed: index-pack failed`（缺祖先对象）。推送前必须先 `git fetch --unshallow origin`。

**文档两份会漂移（已知问题）**：`yan/*.md` 是工作副本（含真实地名/称谓），`ref-firmware/docs/*.md` 是推送版（已脱敏）。改完工作副本后必须重新 `cp` + `sed` 同步一次再推，否则远端是旧版——已经发生过一次（`HANDOFF.md` 落后 1.1KB）。

**⚠️ 底座来源不一致（必须处理）**：
- 我们 clone 的是 `LazyYoun/youn-ink-fourcolor-firmware` 的 `2bp` 分支
- Wiki 社区收录并验证过的是 `shiqizhenyes/youn-ink-fourcolor-firmware` 的 `2bp-community` 分支（NOTE4C 四色 v6.6.3.1）
- **两者不是同一分支**。上机前应 diff 一遍，重点看 EPD 驱动、分辨率、颜色映射是否一致

---

## 三、环境要求

| 项目 | 值 |
|---|---|
| 框架 | **ESP-IDF v6.0**（上游 README:128 `source ~/Documents/esp/v6.0/esp-idf/export.sh`） |
| 目标芯片 | ESP32-S3 |
| 分区表 | `partitions/v2/16m.csv`（sdkconfig.defaults:15） |
| Flash | 16MB，**第一次刷机前必须完整备份** |
| 依赖声明 | `dependencies.lock` 只写 `>=5.0`/`>=5.3`，**没有一处 pin 6.0** |
| 电脑端 | Python 3.8+；BLE 工具需 `pip install bleak` |

**编译（已在 2026-12-01 实测通过）**：
```powershell
# 必须在 PowerShell 里跑：idf_tools.py 明确拒绝 MSys/Mingw（Git Bash）
cd C:\Users\Sherdon\esp\esp-idf
. .\export.ps1
$env:IDF_SKIP_CHECK_SUBMODULES="1"     # openthread 等用不到的子模块缺失时跳过检查
cd C:\yan\ref-firmware\firmware        # 路径必须短，见 §五 坑①
idf.py -DIDF_TARGET=esp32s3 build      # 非交互；set-target 会要交互确认，非交互环境会失败
```

**本机已装环境**（可直接复用）：

| 组件 | 位置 |
|---|---|
| ESP-IDF v6.0 源码 | `C:/Users/Sherdon/esp/esp-idf` |
| 工具链 | `~/.espressif/tools/xtensa-esp-elf/esp-15.2.0_20251204` |
| Python 环境 | `~/.espressif/python_env/idf6.0_py3.10_env` |
| 子模块 | 21 个中缺 `openthread`（Thread 协议，用不到），已用 `IDF_SKIP_CHECK_SUBMODULES=1` 绕过 |
| 蓝牙控制器库 | `components/bt/controller/lib_esp32c3_family/` 需手工放置（S3 与 C3 共用这套 BT 控制器） |

> 该目录由 `esp32c3-bt-lib` 仓库提供。`git submodule update` 在代理环境下拿不到固定 SHA，可行做法是下载对应提交的 tarball 直接解压到位（1.9MB，9 秒）：
> `https://ghfast.top/https://github.com/espressif/esp32c3-bt-lib/archive/<sha>.tar.gz`
> 缺这个库时链接报 `libbtdm_app.a missing`。

**三个已知的配置点**（都已在 `sdkconfig.defaults.esp32s3` 里写好并注释）：
`CONFIG_BT_BLUEDROID_ENABLED=y`（代码用 Bluedroid API）、`CONFIG_BT_BLE_42_FEATURES_SUPPORTED=y` + `CONFIG_BT_BLE_50_FEATURES_SUPPORTED=n`（二者互斥）。

---

## 四、我们加了什么（4 个模块）

| 模块 | 文件 | 职责 |
|---|---|---|
| 日程存储 | `main/common/schedule_storage.h/.cc` | cJSON + SPIFFS，tmp+rename 原子写，HTTP CRUD `/api/events` |
| 日程页面 | `main/ui/renderers/rawdraw/schedule_renderer.h/.cc` | 日/月/详情三视图，四色语义，远程控制接口 |
| BLE 控制 | `main/common/ble_control.h/.cc` | 命令队列（BTC task 入队 → UI 线程消费），`0xF004` 状态快照 |
| OTA 回滚 | `main/common/ota_manager.h/.cc` | 双信号健康确认 + SHA256 校验 + `mark_valid` 补链 |

**接入点**（改过的上游文件）：
- `main/CMakeLists.txt` — 注册 4 个新源文件
- `main/application.h/.cc` — 初始化、主循环心跳、`RequestManualSleep`、`OnBootDoubleClick`
- `main/ui/rawdraw_ui_manager.h/.cc` — 新页面 ID、渲染器注册、快捷切换
- `main/ui/renderers/rawdraw/ap_transfer_server.cc` — 挂载 `/api/events` 与 `/api/ota/*`
- `main/common/ble_gatt_service.h/.cc` — `0xF004` 特性、命令路由
- `main/common/bluetooth_manager.cc` — 广播间隔 20~40ms → 1000~2000ms

---

## 五、⚠️ 验证状态：哪些是真的，哪些只是核对

### 已验证（可复现）

- ✅ **已编译通过**（2026-12-01，ESP-IDF v6.0 + xtensa-esp-elf 15.2.0，见下表）
- `tools/` 三个 Python 工具的语法与结构布局（`push_schedule.py` 的 ICS 解析有真实断言测试，跑通过）
- 32 字节状态快照的 struct 布局对齐（`<2sBBBBHBBBBBBIBBB11s` = 32 字节）
- 括号平衡、符号存在性、API 签名形似

**编译结果**

| 项 | 值 |
|---|---|
| `yan.bin` | 3,252,512 B（3.10 MB），`0x31a120` |
| OTA 槽容量 | 4,128,768 B（3.94 MB），`0x3f0000` |
| **占用** | **78.8%**，剩余 0.84 MB |
| Bootloader | 16,640 B（自身分区剩余 49%） |
| 四个新模块 | 全部链接进 ELF（`schedule_renderer` / `schedule_storage` / `ble_control` / `ota_manager` 均在 `.map` 中） |

> 剩余 0.84 MB 是这块屏的**功能预算上限**。再加中文字库、图形库、更多协议都会啃这块，超了就编不过（app 分区固定 3.94 MB）。

### 产物名与「小智」血统

产物曾叫 `xiaozhi.bin`，因为 `CMakeLists.txt:17` 是上游的 `project(xiaozhi)`——ESP-IDF 用 `project()` 名给产物命名。
本仓库已改为 `project(yan)`，产物现为 **`yan.bin` / `yan.elf` / `yan.map`**（体积不变，`0x31a120`）。

仍在仓库里出现 `xiaozhi` 的地方**都不是我们的身份**，不要改：

| 位置 | 是什么 |
|---|---|
| `main/components/78__xiaozhi-fonts/` | 上游字体组件目录名，改了要连 CMake 一起动 |
| `scripts/spiffs_assets/build_all.py` 的 `wn9_nihaoxiaozhi_tts` | 语音唤醒词模型名（"你好小智"），是模型文件名不是项目名 |
| `managed_components/espressif__esp-sr/` | 乐鑫语音库自带的唤醒词列表 |

### 编译踩的三个坑（换机器必踩，务必先看）

**① 工程路径必须短，否则链接阶段直接崩**

```
ninja: fatal: CreateProcess: The parameter is incorrect. (is the command line too long?)
```

Windows `CreateProcess` 命令行上限 32767 字符，而每个 `-I` 头文件路径都要重复一遍工程绝对路径。工程放在
`C:/Users/Sherdon/WorkBuddy/2026-11-29-07-26-27/eink-calendar/...`（94 字符前缀）**编不过**；
搬到 `C:/yan/ref-firmware/firmware`（29 字符）后通过。**这是换机器第一件要确认的事。**

**② BLE 4.2 与 5.0 在 IDF 6.0 里互斥，且默认值变了**

`components/bt/host/bluedroid/Kconfig.in:1565` 原话：**"BLE 4.2 and BLE 5.0 cannot be used simultaneously"**；
默认值从 IDF 5.x 的"所有目标都 y"改成 **"只有 ESP32 是 y，其它目标默认 n"**。
后果：`esp_ble_gap_start_advertising` / `config_adv_data_raw` / `stop_advertising` 全部被编译掉，链接报 undefined reference。

已在 `sdkconfig.defaults.esp32s3` 写入并注释：
```
CONFIG_BT_BLE_42_FEATURES_SUPPORTED=y
CONFIG_BT_BLE_50_FEATURES_SUPPORTED=n
```
**代价**：放弃 5.0 的 2M PHY / 扩展广播。当前 BLE 只跑控制命令（几十字节），1M PHY 完全够。
将来若要 2M PHY，必须把 `bluetooth_manager.cc` 整体改用 `esp_ble_gap_ext_adv_*`，两者不能共存。

**③ mbedTLS 4.x 把 sha256 挪走了**

IDF 6.0 带 mbedTLS 4.x，`<mbedtls/sha256.h>` 变成**私有头**（`tf-psa-crypto/drivers/builtin/include/mbedtls/private/sha256.h`）。
`ota_manager.cc` 已改用 PSA Crypto：`psa_hash_setup/update/finish` + `PSA_ALG_SHA_256`（mbedTLS 3/4 都支持）。

另外 `-Werror` 下两个必踩点：`esp_partition_t::label` 是固定 `char[]`，判 NULL 会触发 `-Werror=address`；
`snprintf` 缓冲区小于 int 最大位数会触发 `-Wformat-truncation`。

### 未验证（**最重要的一段**）

- ❌ **从未上机**——实物屏还没到手（这是现在唯一的大缺口）
- ❌ BLE 广播能否被发现、GATT notify 实际投递
- ❌ OTA 写槽、重启、坏镜像回滚是否真能工作
- ❌ 四色屏三视图渲染效果、长按事件、12s 节流下的手感
- ❌ NFC 场检测唤醒、RTC 闹钟唤醒

**编译已过，下一步就是上机。** 按 `FLASH-CHECKLIST.md` 走，第一步是备份 16MB Flash。

---

## 六、已知缺陷清单（带行号，均已核实）

### P1 数据安全（会静默毁数据）
| 位置 | 问题 |
|---|---|
| `photo_storage.cc:337` | `format_if_mount_failed = true` —— 一次挂载失败就格式化 8MB，照片和日程一起无声清空 |
| `main.cc:60-66` | NVS 写满即 `nvs_flash_erase()`，Wi-Fi 凭据和所有设置一起没 |

### P2 功能残缺
| 位置 | 问题 |
|---|---|
| `application.cc:624-626` | `CanEnterSleepMode()` 直接 `return false`，一票否决整个休眠判决层 |
| `weather_api.cc:379` | `weather_api_init` 有定义、**全仓库零调用**，天气页永远无数据 |
| `config.h:23/24/27` | 按键宏还叫 `TODO_UP_BUTTON_GPIO`，硬件确认流程没走完 |

### 已撤销的误判
- ~~`photo_storage.cc:267-273` 有 use-after-free~~ —— **错误**。逐行核对：先判空 → `fputs` → `free` → `cJSON_Delete`，代码正确。上游 `ap_transfer_server.cc:782` 与我们 `schedule_storage.cc:160-169/293-299` 的 cJSON 释放也都正确。

---

## 七、深度唤醒方案（现状 + 缺口）

这一节是当前最值得动的地方，单独详述。

### 7.1 现有三层结构

**① 判决层 `SleepManager`（`common/sleep_manager.cc`，137 行，已编译）**
- 设计：忙投票（Net/Audio/Display/Ui/Nvs/Todo/Protocol）+ hold/release + 时间截止
- **实际状态：投票在跑，判决没人问**
  - `sm_kick` / `sm_set_busy` 真的被调用：`custom_lcd_display.cc:164/353/393/413/1389/1424/1540`、`audio_service.cc:789`
  - 但 `CanSleepNow()` / `PrepareForLightSleep()` / `ScheduleTimerWakeup()` **全仓库零调用**
  - 且 `CanSleepNow()` 第一行就 `if (!Application::GetInstance().CanEnterSleepMode()) return false;`，而后者恒 `false` —— 即使有人问，答案也永远是"不能睡"
- `ScheduleTimerWakeup()`（`sleep_manager.cc:114-122`）**内部有真正的 `esp_sleep_enable_timer_wakeup`**，但从未被调用

**② 触发层（唯一真正生效的路径）**
- `ArmSyncSleepTimer()`（`application.cc:495`）：NVS `sync_interval` 默认 **30 分钟**，`esp_timer` 单次触发 → `EnterScheduledSleep()`
- **武装时机只有三处**：Wi-Fi 连上（`application.cc:345`）、局域网 HTTP 关闭（:258）、相册轮播关闭（:223）
- **⚠️ 启动时不武装**。也就是说：**Wi-Fi 连不上就永不休眠**，一直全速运行耗电

**③ 执行层**
- `EnterScheduledSleep()`（`application.cc:535-556`）：检查本地 HTTP 服务/轮播 → `ota_manager::ConfirmBootNow()` → `esp_wifi_disconnect()` → `esp_wifi_stop()` → `esp_sleep_enable_ext0_wakeup(GPIO0, 0)` → `esp_deep_sleep_start()`
- `EnterManualSleep()`（`application.cc:558-579`）：同上，多一步停 HTTP 服务，供 BLE `sleep` 命令调用
- `ap_transfer_server.cc:167-168`：传图模式退出时也走同一套

### 7.2 能做到什么（诚实结论）

| 能力 | 现状 |
|---|---|
| 深睡功耗 | 可达 ~7 µA（ESP32-S3 datasheet 量级），2000mAh 理论数月 |
| **自主唤醒** | ❌ **做不到**。唯一唤醒源是 `ext0` = BOOT 键（GPIO0，低电平） |
| 唤醒后果 | 等于冷启动：bootloader → `app_main` → 全量初始化，几秒 |
| 唤醒后行为 | `application.cc:311-317`：闪 LED + 请求刷新一次，然后等 Wi-Fi 重连 |
| 定时刷新日程 | ❌ 做不到 —— 睡下必须人手按 |

**一句话：现在的屏是"待机到天荒地老、按一下才亮"的相框，不是日程牌。**

### 7.2.1 能不能"网络唤醒"或"蓝牙唤醒"——**不能，是硬件限制，别在这上面浪费时间**

ESP-IDF 官方文档（[睡眠模式 · ESP32-S3](https://docs.espressif.com/projects/esp-idf/zh_CN/v5.1.5/esp32s3/api-reference/system/sleep_modes.html)）原文：

> 在 Light-sleep 和 Deep-sleep 模式下，无线外设会被断电。因此，在进入这两种睡眠模式前，应用程序必须调用恰当的函数……来禁用 Wi-Fi 和 Bluetooth。在 Light-sleep 或 Deep-sleep 模式下，**即使不调用这些函数也无法连接 Wi-Fi 和 Bluetooth**。如需保持 Wi-Fi 和 Bluetooth 连接，请启用 Wi-Fi 和 Bluetooth Modem-sleep 模式和自动 Light-sleep 模式。

含义：深睡时 RF、Wi-Fi MAC、BT Link Controller 全部断电，**没有任何"收包唤醒"机制**（ESP32 没有 PC 的 WoWLAN 对应物）。所以：

| 方式 | 深睡 7 µA 下能否唤醒 |
|---|---|
| RTC 定时器 | ✅ |
| GPIext0 / ext1（仅 RTC GPIO：GPIO0~21） | ✅ |
| 触摸 | ✅ |
| ULP-RISC-V | ✅ |
| Wi-Fi 数据包 / DTIM | ❌ 射频已断电 |
| BLE 连接 / 广播 | ❌ 控制器已断电 |
| UART | ❌ 仅支持 Light-sleep |

**想要手机随时能连上 → 就必须不睡。代价（ESP32-S3 官方量级）：**

| 模式 | 电流 | 相对深睡 |
|---|---|---|
| Deep-sleep | **7 µA** | 1× |
| Light-sleep（外接 32.768kHz 晶振） | ~230~240 µA | ~33× |
| Modem-sleep（Wi-Fi 保连接，CPU 运行，RF 间歇关） | ~17.9 mA | ~2500× |

**因此三条可选路线**：
1. **定时唤醒**（RTC 闹钟 / `esp_sleep_enable_timer_wakeup`）——7 µA，日程牌正解（早上自动亮）
2. **NFC 碰一碰唤醒**（GPIO7 场检测 → ext1）——7 µA，唯一"零静态功耗的隔空交互"，这是这块板独有的
3. **保持在线**（BLE 广播 或 Wi-Fi Modem-sleep）——放弃深睡，电流涨 33~2500 倍，只在"必须随时远程指挥"时才值得

**代码现状（已核对）**：
- 真实唤醒源只有 `ext0(GPIO0)`：`application.cc:554`、`:572`、`ap_transfer_server.cc:167`
- `esp_sleep_enable_timer_wakeup` 只出现在死代码 `sleep_manager.cc:118` 和 `main.cc:53`（掉电重启保护用 500ms）
- `bluetooth_manager::Disable()` 只在 `RequestManualSleep()`（`application.cc:590-594`）调用；**定时休眠路径没关 BLE**，随它一起进深睡。功能上无碍（射频本来断电），但按官方建议睡前应显式 disable，建议补齐

### 7.3 硬件其实全齐，差三处接线

| 硬件 | 现状 |
|---|---|
| **PCF8563 RTC** | 驱动完整：`SetAlarm(tm)`、`DisableAlarm()`、`EnableInterrupt()`、`IsAlarmFired()`、`ClearAlarmFlag()`，连倒计时 `StartCountdownTimer(sec)` 都有（`rtc_pcf8563.h`） |
| **RTC INT 引脚** | `config.h:36` `RTC_INT_GPIO = GPIO_NUM_5`，属于 ESP32-S3 的 RTC GPIO（0~21），**可以作唤醒源** |
| **内部 RTC 定时器** | `esp_sleep_enable_timer_wakeup(us)` 直接用，不需要外部芯片 |
| **NFC 场检测** | FD = GPIO7，同样是 RTC GPIO，可作"碰一碰唤醒" |

**要补的三处：**

1. **睡前设闹钟**：`EnterScheduledSleep` / `EnterManualSleep` 在 `esp_deep_sleep_start()` 前调用 `rtc->SetAlarm(下一个刷新时刻)` + `rtc->EnableInterrupt(true)`
2. **`ext0` 改 `ext1`**：`ext0` 只支持**一个**引脚，要同时支持 BOOT 键和 RTC INT，必须换 `esp_sleep_enable_ext1_wakeup(BIT(GPIO0) | BIT(GPIO5), ESP_EXT1_WAKEUP_ANY_LOW)`
3. **醒来按因分流**：现在只判 `ESP_RST_DEEPSLEEP`。要再细分 `esp_sleep_get_wakeup_cause()`：闹钟唤醒 → 刷当天日程 → **不连 Wi-Fi 直接再睡**；按键唤醒 → 正常交互流程

### 7.4 两个必须注意的坑

- **精度**：ESP32 内部 RC 振荡器做定时唤醒有偏差（典型 ±5%），30 分钟可能差一分多钟，一天累计就难看了。**日程牌应该用 PCF8563**——它自带 32.768kHz 晶振，深睡时独立供电，闹钟准。
- **OTA 与深睡冲突**：深睡唤醒会重新走 bootloader。若 `SKIP_VALIDATE_IN_DEEP_SLEEP` 生效，OTA 状态检查被跳过。所以两个睡前路径都已加了 `ota_manager::ConfirmBootNow()`——改动这块时**不要删掉它**。

### 7.5 顺带一个耗电真相

每次唤醒要全刷四色屏，10~12 秒，期间 MCU 全速。**主要开销是这 10 秒，不是睡眠本身。** 所以优化顺序是：先减少刷新次数（内容没变就不刷、合并更新），再谈唤醒频率。

---

## 七之补、NFC 能力边界：**不能当门禁卡 / 打印卡用**

### 结论

**这块板的 NFC 只能当"标签"，不能当"卡"，也读不了别人的卡。** 三层都堵死：

| 层次 | 事实 | 后果 |
|---|---|---|
| 没有读卡器 | GT23SC6699 官方定位是 `Energy Harvesting NFC Forum Type 2 Tag with field detection pin and I2C interface`；三种用法只有「MCU 共享 EEPROM」「SRAM 透传」「能量收集取电」 | **读不出原卡的 UID 和内容**，复制从源头就断了 |
| 协议族不对 | 它是 NFC Forum **Type 2**（NTAG 同族）。门禁/打印卡绝大多数是 **Mifare Classic（M1/S50）**，靠扇区 Key A/B 认证 | 读卡器发认证指令时，Type 2 芯片收到的是**无效命令**，直接不开门。这是协议层不可能，不是"没配好" |
| UID 不可改 | Type 2 标签 UID 出厂固定；M1 复制卡（UID/CUID/FUID）之所以能"骗"读卡器，靠的就是可写 0 扇区 | 很多门禁/打印系统绑定 UID 做防复制，改不了 UID 就过不去 |

补充：若原卡是 **125kHz ID 卡**，那连频段都不同（NFC 是 13.56MHz），物理上无法应答。

### 怎么判断手上那张打印卡是什么类型

用手机装 NFC Tools / TagInfo，把卡贴上去看：

- 显示 **Mifare Classic 1K / 16 sectors** → M1 卡，本板无法模拟
- 显示 **Type 2 / NDEF** → 本身就是标签，不是门禁卡
- 手机**完全无反应** → 大概率 125kHz ID 卡，更不可能

### 真要去掉那张实体卡，走别的路

1. 手机钱包模拟（多数安卓支持模拟未加密 M1；加密的看机型）
2. 买 CUID / FUID 复制卡（几块钱，比改固件靠谱得多）
3. 找发卡方补一张——最省事

### 本板 NFC 的正确用途

不是当卡，是**当唤醒开关**：手机贴一下 → 场检测拉低 GPIO7 → ext1 唤醒深睡的屏幕 → 刷出当天日程。零静态功耗、免配对、免 Wi-Fi。见 §7.2.1。

---

## 七之二、社区固件横向调查（2026-12-01，GitHub API 实查）

Wiki 只列了 10 个四色项目，GitHub 实际搜到 **21 个**。按"是否是可编译的完整固件"筛完，值得看的四个：

| 项目 | 星 | 体量 | 性质 | 有 OTA | 有本地日程 |
|---|---|---|---|---|---|
| `alexclmy/Paperwake` | 9 | 1173 文件 | **上游同源的大改 fork** + PC 排版器 | ❌ | 半（推送式） |
| `ckwcfm/note4c` | 0 | 61 文件 | **从零重写**的精简固件 + host 核心 | ✅ A/B + GitHub Release | ✅ `.ics` 订阅 |
| `KyleBing/zectrix-note4c-carte` | 0 | 183 文件 | 中文多 App 固件 | ❌ | ✅ 日程/待办 |
| `fiedoruk/emini-home` | 35 | 153 文件 | 独立精简固件（自写 components） | ❌ | ❌ |

**最该读的是 `ckwcfm/note4c`**（MIT）。它独立解决了我们没做好的几件事：

- `components/note4c_core/src/ics_parser.cpp` **43 KB**：完整 RFC 5545（行折叠、`VTIMEZONE`、`RRULE` 四种频率、`EXDATE`、`RECURRENCE-ID`、跨天全天事件）。我们的 `push_schedule.py` 只做了最小解析。
- `components/note4c_core/` 是**可在 PC 上编译的纯逻辑层**，配 `tests/`（C++ + Python）和 `examples/simulator.cpp`、`examples/calendar_preview.cpp`——**没有硬件也能跑测试和出图**。这正是 `PLAN.md` 里说的"PC 端渲染预览"。
- `firmware/main/github_ota.cpp`（20 KB）+ `.github/workflows/release.yml`：A/B 槽写入 + 镜像 hash 校验 + 从 GitHub Release 自动查更新。与我们 `ota_manager` 思路相同，但多了自动更新入口。
- `docs/HARDWARE_SAFETY.md` + `tools/backup_flash.py`：把"先备份 16MB"做成了工具。

`Paperwake` 的价值在渲染：它的编辑器在 PC 上跑**与设备同一套打包代码**（"same code that packs the bytes, pixel for pixel"），还有 CC0 图库与抖动算法；但它是**推送式**（PC 排版 → 局域网推图），设备端不存日程，且**没有 OTA**。

**没人做我们这套组合**：设备端本地日程 + BLE 双向命令通道 + 双信号回滚确认。这是可以继续守住的差异点。

### `fiedoruk/emini-home` 的三条硬货（35★，MIT，0.6 为最终版）

定位是"一天的海报"：天气 / 天空（日出日落月相，**设备端自己算，不联网**）/ 空气（欧洲 AQI、PM2.5、UV、花粉）/ 一条新闻 / 一张便签。五种屏 × 三种构图。**没有任何日历或日程模块。**

它的价值不在功能，在**实测数据和一个被注释写明的坑**：

**① 整屏刷新实测 25 秒**（README「Status」段亲口写的，USB 供电下测得）。
我们此前一直按 10~12 秒估算，**差了整整一倍多**。直接影响三处：OTA 的观察窗口、心跳节拍、翻页手感预期；固件里那个 12 秒节流也应改成 25 秒量级。

**② `CONFIG_PM_SLP_DISABLE_GPIO` 在 ESP32-S3 上是被强制的，且 defaults 里的写法会被静默忽略**。
`home_power.c` 注释原文：`ESP_SLEEP_GPIO_RESET_WORKAROUND` 默认为 y，且它会 `select PM_SLP_DISABLE_GPIO if FREERTOS_USE_TICKLESS_IDLE`。
后果：在 `sdkconfig.defaults` 里写 `# CONFIG_PM_SLP_DISABLE_GPIO is not set` **无效**，Kconfig 的 select 优先——**要查生成的 sdkconfig，不能只看 defaults**。
正确做法是 `gpio_sleep_sel_dis(pin)` 逐脚释放，只放必须在睡眠中保持行为的脚。

**③ 刷新等 BUSY 的那 25 秒里，芯片会掉进 light sleep——CS 悬空会让面板在自己的周期里收到假选中**。
它的处理：把三个按键、电源锁存 GPIO17、面板电源 GPIO6、状态灯 GPIO3，以及 **CS(11) / RST(10) / DC(9)** 全部 `gpio_sleep_sel_dis()`。
这解释了我们之前只敢写"开 PM 可能影响 SPI 时序"的那个担心——**机理就是这个，且已有正确解法**。

**④ light sleep 的 GPIO 唤醒必须用电平，不能用边沿**：睡眠时 GPIO 外设不供时钟，边沿永远不会发生，所以用 `gpio_wakeup_enable(pin, GPIO_INTR_LOW_LEVEL)`。

另外两个可直接照抄的点：`CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y`（就是之前建议加的那行日志通道），以及它的**分区表与我们完全一致**（`ota_0`/`ota_1` 各 `0x3f0000` + `assets` 8 MB），说明我们的布局就是这块板的标准做法。

它的中文化也值得学：Noto Sans CJK 的 GB2312 子集（6763 字）、**按字断行**、界面文案全中文（`9月15日` 这种日期格式）。我们的思源黑体已编进固件，但中文断行逻辑尚未验证。
（顺带一个体积参考：它把字体生成为 9.7 MB 的 C 源文件，但 6763 个 16×16 点阵实际只有约 216 KB 数据，源码体积是十六进制字面量的膨胀。）

**为什么不能拿它当底座**：没有日程、没有 OTA（只能 USB 刷）、0.6 之后不再加功能、只在一台 NOTE4C 上验证过。

另有一个非固件但直接可用的工具：`vashzsun/zectrix--feishu-sync` —— 桌面程序（PySide6 + APScheduler），把**飞书日历事件与未完成任务**同步到这块屏，支持定时同步与托盘常驻。注意它推的是**极趣云 API**，要求云端 Key，不是局域网直连。

---

## 八、工具清单

| 工具 | 用途 | 依赖 |
|---|---|---|
| `tools/push_schedule.py` | 推日程（JSON / ICS 导入，标题含"开庭/截止"自动判色） | 标准库 |
| `tools/ble_control.py` | BLE 控制：`page` / `key` / `goto` / `refresh` / `sleep` / `status` / `watch` | `bleak` |
| `tools/ota_push.py` | OTA 推送：分块上传 + SHA256 + 重启后自动验证 | 标准库 |

BLE 命令示例：
```bash
python tools/ble_control.py status
python tools/ble_control.py goto 2026-11-30 --view day
python tools/ble_control.py page schedule
```

---

## 九、给接手者的三条约定

1. **不要把"静态核对通过"说成"能运行"。** 本项目所有结论的判定边界写在 `PLAN.md` 附录，改动前先读。
2. **动 `sdkconfig` 要谨慎。** 尤其 `BOOTLOADER_SKIP_VALIDATE_ALWAYS=y` 与 OTA 回滚的关系、BT 协议栈选择。改之前先跑通一次编译做基线。
3. **刷机前先备份 16MB Flash。** 这是所有白屏事故的唯一解药，四色屏刷错固件（如黑白版固件）会白屏且回滚救不了。

---

## 九之补、另一块开发板：小纸 Pico（**独立项目，勿混入本仓库**）

作者已决定两台都买（2026-11-30）。**本仓库只管 NOTE4C，小纸 Pico 另开工程。**

| 项目 | 小纸 Pico（RDP-G01-W） |
|---|---|
| 价格 | ¥429 |
| MCU | ESP32-S3，512KB SRAM + 8MB PSRAM + 16MB Flash |
| 屏 | 4.7″ **684×1216**、约 297 PPI、**原生 16 灰阶（黑白）**、**竖屏**、无背光 |
| 交互 | 两点电容触控（CST836U）+ 3 个**触摸**按键 + 加速度计（SC7A20HTR）+ 蜂鸣器 |
| 存储 | microSD（最大 512GB，FAT32） |
| 电 | 2050mAh **可更换**电池，USB-C |
| 无线 | Wi-Fi 2.4G + BLE 5.0 @ 2Mbps PHY |
| 无 | NFC、麦克风、喇叭 |

**关键差异（决定了代码不可复用）**

- **框架版本不同**：小纸 Pico 要 **ESP-IDF v6.1**，本仓库要 **v6.0** → **必须两套工具链并存**，导出脚本分开
- **分辨率/方向/颜色/驱动全不同**：本仓库的 `schedule_renderer.cc` 全部坐标基于 400×300 横屏四色，**一行都不能用**
- **官方开源**：`MindReset/read_pico_firmware`，主体 **Apache-2.0**；扩展点清晰——`main/apps/` 写 `app_desc_t` 回调 + `main/app/app_registry.c` 注册；`tools/` 有字体与图片转换脚本

**三条硬限制**

1. **屏幕 VCOM 出厂锁在 PMU 里**，启动时读取，不提供用户修改入口 → 驱动可改，但**换屏基本不可能**
2. **EPD 驱动基于 epdiy，LGPL-3.0-or-later** → 自用随意；**分发修改后的驱动须按 LGPL 开源驱动改动**（Apache 主体不覆盖这部分）
3. `sdkconfig.defaults` 的 120MHz Flash/PSRAM 时序**绑具体 Flash 型号**，官方明说 `sdkconfig.ci` 只用于编译检查，别套到别的板子

**分工建议**：NOTE4C 做桌面日程牌（颜色语义是它的独有能力）；小纸 Pico 做案卷速览 / 阅读器（灰阶 + 触控 + 便携）。

---

## 十、下一步（按 `PLAN.md`）

1. **阶段 0**：装 ESP-IDF v6.0 → `idf.py build`，拿到第一份报错清单
2. **阶段 1**：收敛编译错误（优先查 Bluedroid 配置、mbedtls 版本分支、`driver` 组件拆分）
3. **阶段 2**：diff `2bp` vs `2bp-community`，决定是否对齐底座
4. **阶段 3**：上机冒烟（先备份 Flash）
5. **阶段 4-6**：数据安全 → 休眠唤醒 → OTA 回滚验收

**待决策**：是否对齐 `2bp-community`、天气模块接线还是摘掉、BLE 5.0 2M PHY 要不要做（建议不做）。
