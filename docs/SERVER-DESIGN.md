# 砚（Yan）平台 · 服务端设计

版本：v0.1 草案（2026-12-01）
状态：**设计阶段，未实现**
适用范围：**三台墨水屏设备共用一套服务端**，砚（NOTE4C）只是其中之一。

---

## 一、目标与约束

**目标**

1. 一套服务端同时服务三台异构墨水屏，不为某台设备写专用协议。
2. 设备**只在该画的时候才画**——刷新（四色 25 秒）是唯一量级级别的耗电项。
3. 断网时设备照旧可用（本地缓存 + 本地渲染）。

**约束**

| 约束 | 数值 / 事实 |
|---|---|
| 设备处于深睡时**无法被推送到** | 深睡断电射频，只能靠它自己醒来签到 |
| 砚的整屏刷新 | 实测参考 25 秒（同期项目数据，待自测） |
| 砚的固件余量 | 871 KB（裁掉 Medium 字体后约 1.4 MB） |
| 设备唤醒成本 | 约 0.11 mAh/次（含 Wi-Fi 连接）；含刷新约 1.25 mAh |
| 三台设备的屏幕能力 | 不同分辨率、不同色彩深度、不同刷新特性 |

第一条决定了整体架构：**没有"服务器推送"，只有"设备签到"**。

---

## 二、设备现状

| 设备 | 屏幕 | 固件 | 渲染位置 | 状态 |
|---|---|---|---|---|
| **砚** | 4.2″ 400×300，黑/白/红/黄 四色 | 自研（ESP-IDF 6.0） | 设备端 | 开发中，固件已能编译 |
| **小纸 Pico** | 4.7″ 684×1216，16 灰阶 | 官方开源（ESP-IDF 6.1） | 待定 | 未到手 |
| **第三台** | **待补** | **待补** | **待补** | 未知 |

第三台设备到手前，所有设备相关逻辑通过 `adapters/` 隔离，**不改核心代码**。

---

## 三、核心思路：内容、呈现、投递分离

这是整套设计的地基。三件事必须分开，否则每加一台设备都要改核心。

| 层 | 谁负责 | 例子 |
|---|---|---|
| **内容** | 服务端 | "12 月 3 日 3 项日程，其中 1 项开庭" |
| **呈现** | 服务端决定「画哪一页」+ 适配层决定「怎么画」 | 砚：日视图四色排版；Pico：竖屏灰度两栏 |
| **投递** | 适配层 | 砚收结构化日程自己渲染；换来的是 Pico 收打包好的位图 |

**投递方式按设备能力二选一**：

- `delivery: "events"` —— 设备端有渲染器，收 JSON 自己排版（砚走这条，最省流量、最灵活）
- `delivery: "image"` —— 设备端只会显示位图，收服务端预渲染的图（需要适配层做像素打包）

---

## 四、能力模型

设备注册时上报能力，服务端此后**只按能力决策**，不按型号写分支。

```json
{
  "device": "A0B1C2D3E4F5",
  "model": "zectrix-note4c",
  "fw": "0.1.0",
  "cap": {
    "w": 400, "h": 300,
    "colors": 4,
    "palette": ["black", "white", "red", "yellow"],
    "delivery": ["events", "image"],
    "render": "local",
    "wake": ["rtc", "button"],
    "transport": "wifi",
    "refresh_s": 25
  }
}
```

`refresh_s` 是关键字段：服务端据此判断"这次唤醒值不值得画"——刷新 25 秒的设备，一次误刷的代价是一次不刷的十倍；而未来若有局部快刷设备（黑白版），策略可以完全不同。

---

## 五、协议

统一前缀 `/api/v1`，全部 POST JSON（除取内容用 GET）。

### 5.1 注册

`POST /api/v1/register` —— 首次开机或能力变化时。

请求 = 第四节的结构。响应：

```json
{"ok": true, "token": "482913", "device_id": "A0B1C2D3E4F5"}
```

每台设备一个令牌，后续所有请求带 `X-Device-Token`。

### 5.2 签到（核心）

`POST /api/v1/checkin`

```json
{
  "device": "A0B1C2D3E4F5",
  "reason": "timer",
  "page": "schedule",
  "date": "2026-12-01",
  "battery": 87,
  "last_paint_ok": true,
  "last_digest": "9f2c1a"
}
```

响应：

```json
{
  "ok": true,
  "paint": true,
  "page": "schedule",
  "date": "2026-12-01",
  "view": "day",
  "digest": "a71b03",
  "delivery": "events",
  "content_url": "/api/v1/content?page=schedule&date=2026-12-01",
  "commands": [],
  "next_wake_s": 1800,
  "stay_awake_s": 0,
  "force_full": false
}
```

字段语义：

| 字段 | 作用 |
|---|---|
| `paint` | **false = 设备不初始化屏幕、直接深睡** |
| `digest` | 本次期望屏上内容摘要，绘制成功后回 ACK |
| `commands` | 服务端排队的指令（切页、强制重刷），随签到下发 |
| `next_wake_s` | RTC 定时器间隔，由服务端决定 |
| `stay_awake_s` | >0 表示保持活跃一段时间，接收后续指令 |
| `force_full` | 强制整屏重刷（洗残影周期到点） |

**设备端判定顺序**：`reason == "button"` → 无条件画；否则看 `paint`。

### 5.3 回执

`POST /api/v1/ack`

```json
{"device": "A0B1C2D3E4F5", "digest": "a71b03", "ok": true, "paint_ms": 25300}
```

服务端把它记为该设备"屏上现在是什么"。**失败也要回**（`ok:false`），否则服务端会以为画成了。

`paint_ms` 用于后续评估刷新策略（真机实测数据回填）。

### 5.4 取内容

`GET /api/v1/content?page=schedule&date=2026-12-01&days=3`

返回结构化数据，格式与砚现有的 `/api/events` 保持兼容，减少两端改动。

### 5.5 取位图（给 `delivery:"image"` 的设备）

`GET /api/v1/frame/{digest}?fmt=bwr2-400x300`

按 `fmt` 打包：`bwr2-400x300`（砚）、`gray4-684x1216`（Pico）等。**同一份内容可以先渲染一次、缓存成多种格式**，避免每次签到都重算。

---

## 六、服务端结构

```
yan-server/
├── core/
│   ├── devices.py      设备注册表、能力、令牌
│   ├── content.py      日程/天气/便签等内容域
│   ├── decide.py       签到决策（paint? next_wake?）
│   └── wake_policy.py  唤醒策略（夜间静默、活跃时段）
├── adapters/
│   ├── base.py         适配层接口：capability / pack()
│   ├── yan.py          砚：events 投递 + 四色打包
│   └── pico.py         小纸：灰度打包（待设备到手）
├── api/
│   └── http.py         上述五个端点
├── store/              SQLite（单文件，NAS 上直接跑）
└── cli.py              推送日程、查看设备状态、强制重刷
```

**适配层接口**（唯一与设备型号相关的代码）：

```python
class Adapter:
    model: str
    def capabilities(self) -> dict: ...
    def pack(self, content: dict) -> bytes: ...      # 仅 image 投递需要
```

上层逻辑（今天该画什么、该不该画、下次几点叫醒）完全共用。

---

## 七、数据模型（SQLite）

| 表 | 关键字段 |
|---|---|
| `devices` | id, model, caps_json, token, last_seen, last_digest, last_paint_at, next_wake_at |
| `contents` | id, kind, payload_json, digest, updated_at |
| `assignments` | device_id, page, content_id, priority |
| `commands` | device_id, cmd_json, created_at, delivered_at |
| `wake_log` | device_id, at, reason, battery, painted, paint_ms |

`wake_log` 不是日志，是**调参依据**：靠它算"实际每次唤醒耗多少电、省了几次刷新"。

---

## 八、决策逻辑

```
desired = resolve(device, now)          # 该显示哪一页、哪份内容
digest  = desired.digest

paint = (device.last_digest != digest)
        or force_full_due(device, now)   # 洗残影周期，默认 3 天
        or has_pending_command(device)

next_wake = wake_policy(device, now)
```

**唤醒策略（初版）**

| 时段 | 间隔 | 理由 |
|---|---|---|
| 06:30–23:00 | 30 分钟 | 日程可能有变动，用户也在看 |
| 23:00–06:30 | 静默，直接定到 06:30 | 夜里没人看，醒来纯浪费电 |

按此估算：每天约 33 次签到 ≈ 3.6 mAh/天；内容真正变化时才付 1.25 mAh。

**这里有个必须承认的取舍**：设备睡着时收不到推送，所以"你下午 2 点改了日程"最多要等 30 分钟才上屏。想更快只能缩短间隔，代价是续航。**这个参数放在服务端，随时可调，不用重刷固件。**

---

## 九、失败与降级

| 情况 | 设备行为 |
|---|---|
| 连不上 Wi-Fi | 不画，按上次 `next_wake_s`（或默认 30 分钟）重试 |
| 连上但服务器不可达 | **不画**，保留旧画面 |
| 签到回包解析失败 | **不画**，下周期重试 |
| 绘制失败 | 回 `ack ok:false`，服务端下周期再让画 |
| 长时间无成功绘制 | 设备侧兜底：超过 3 天未成功刷新 → 强制重画一次 |

原则：**宁可显示旧内容，也不要显示半张图。** 墨水屏双稳态，旧画面自己留着。

---

## 十、安全

- 每台设备一个 32 位令牌，注册时下发，之后所有请求带 `X-Device-Token`。
- 仅监听局域网，不暴露公网。
- 砚的 AP 配网模式允许取令牌（物理近场，非密码学）——已知局限，记录在案。
- 暂不做 TLS：设备侧证书管理成本高于收益；局域网内先接受。

---

## 十一、部署

- **目标位置**：UGREEN NAS（常开、固定 IP、断电不影响）。
- 形态：单进程 Python + SQLite + Docker 镜像，无外部依赖。
- 备份：SQLite 单文件，NAS 快照即可。
- 备选：先在这台 PC 上跑通，再迁 NAS。

---

## 十二、演进阶段

| 阶段 | 内容 | 依赖硬件 |
|---|---|---|
| 1 | 服务端骨架 + 砚的签到/回执 + 30 分钟策略 | 否 |
| 2 | 上机验证：签到 → 不画 → 睡；改数据 → 画 | **是** |
| 3 | 接入小纸 Pico（适配层 + 灰度打包） | 是 |
| 4 | 接入第三台设备 | 是 |
| 5 | 内容域扩展（天气、案卷摘要、提醒音） | 否 |

阶段 1 现在就能写，但**必须先在真机上验证"设备端不画也能睡"这条链路**——否则服务端再聪明也没用。

---

## 十三、未决问题

1. **第三台设备是什么？** 屏幕规格、固件开放程度决定它走 `events` 还是 `image`。
2. **服务器最终跑在哪？** NAS 还是 PC。
3. **签到间隔要 30 分钟还是 15 分钟？** 影响续航与新鲜度的平衡，可先按 30 分钟上线，实测后调。
4. **砚是否需要保留 BLE 备用通道？** 目前保留，若砍掉可再省 510 KB。
