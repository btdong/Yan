# 砚（Yan）平台 · 服务端设计

版本：**v0.2**（2026-12-01，据服务器实况重写）
状态：**设计阶段，未实现**
服务器：`lawdn.cn`（腾讯云轻量 `VM-24-10-ubuntu`，`ubuntu@106.53.193.17`）
适用范围：**三台异构墨水屏设备**共用

---

## 一、三台设备（已确认）

| 设备 | 硬件 / 系统 | 客户端形态 | 屏幕 | 现状 |
|---|---|---|---|---|
| **砚** | ESP32-S3，自研固件（IDF 6.0） | 单片机固件 | 4.2″ 400×300 四色 | 开发中，已能编译 |
| **小纸 Pico** | ESP32-S3，官方开源固件（IDF 6.1） | 单片机固件 | 4.7″ 684×1216 16 灰阶 | 未到手 |
| **Kindle PW3** | Android 8.1（越狱后跑 App） | **自研 Android App `law-calendar` 2.6** | 6″ 300ppi 16 灰阶 | **已在生产运行** |

**关键差异：第三台不是单片机，是一个 Android App。** 它能自己渲染富文本、有自己的 OTA（`version.json` + APK）、有后台任务。所以"统一协议"不能假设对方是哑终端。

---

## 二、服务器现状（实探，2026-12-01）

这台 VPS 上已经跑着四样东西：

| 组件 | 端口 | 作用 |
|---|---|---|
| **nginx** | 80 / 443 | 反代 + 静态文件 + 注入 Kindle 命令头 |
| **Radicale** | 5232（本地） | **CalDAV 日历真相源**（`/caldav/denglaw/law-calendar/`） |
| blog-v2（Flask/gunicorn） | 8081（本地） | 博客 |
| court-sms-gateway | 8083（本地） | 法院短信网关（另一项目） |

### 已经存在的"设备通道"（Kindle 在用）

```nginx
location = /k/cmd { alias /var/www/html/k/cmd.txt; }        # 4 字节命令，现为 "keep"
location = /k/up  { return 204; }                            # 上报端点
location /caldav/ {
    access_log /var/log/nginx/kindle.log klog;
    add_header X-Kindle-Cmd "keep" always;                   # 命令随 CalDAV 响应头下发
    proxy_pass http://127.0.0.1:5232/;
}
```

**实测行为**（`access.log`，2026-12-01）：

```
每小时 :09 与 :39 各一次，间隔精确 30 分钟
GET /k/cmd                                   → 200，4 字节（"keep"）
GET /caldav/denglaw/law-calendar/?b=59&u=209949&w=1796067571&s=normal → 200
```

上报参数：`b`=电量%、`u`=运行秒数、`w`=未知（疑似唤醒计数）、`s`=状态。

**这说明：30 分钟轮询 + 命令随同步响应下发的模型，已经在这台服务器上跑通了**，而且 Kindle App 承担了 CalDAV 同步 + 命令解析两件事。

---

## 三、由此得出的架构选择

原 v0.1 设想是"新写一套专用服务端 + 自建协议"。看过实况后**降级为两级方案**，优先复用已在生产运行的通道。

### Tier 1（推荐先做）：复用 Radicale + 静态文件，**零新服务**

```
Radicale（日历真相源，Kindle 已在用）
   │
   ├── Kindle App ── 直接 CalDAV 同步（现状，不动）
   │                  命令走响应头 X-Kindle-Cmd
   │
   ├── 砚 ────────── GET /k/yan/events.json   ← 转换器生成
   └── Pico ──────── GET /k/pico/events.json  ← 同一份，格式按需
                    命令走 /k/cmd.json（或 /k/{device}/cmd.json）
```

**新增的东西只有**：

1. **一个转换器**：Radicale → `events.json`（Python，可 cron 每 5 分钟，也可请求时生成）。逻辑直接复用本地已有的 `tools/push_schedule.py` 的 ICS 解析部分——**不需要在单片机上写 ICS 解析器**。
2. **几个静态文件**：`/k/yan/events.json`、`/k/cmd.json`。
3. **一条 admin 命令**（在 VPS 上）：写 `cmd.json`，例如 `{"cmd":"page","page":"calendar"}`。

**版本判断**：`events.json` 的 **ETag / 内容摘要**。砚只需在 NVS 里记 8 字节"我上次画的是哪个摘要"——注意这跟之前否掉的"存整帧哈希"完全不同：**8 字节的服务器版本号，不是 30 KB 的画面**，而且版本号由服务器给，不是设备猜。

### Tier 2（需要时再加）：薄服务

当出现这些需求才值得写：per-device 统计、`stay_awake`、按设备下发不同唤醒间隔、命令确认。
那时再上 v0.1 里的 `/api/v1/checkin` 协议，砚加一个 HTTP 客户端即可，Kindle App 可选择性迁移。

**取舍**：Tier 1 一天能上线、无新进程要运维、复用现有 TLS 与鉴权；代价是没有服务端智能（不能按设备差异化唤醒、没有绘制回执）。对一个"日程牌"来说，Tier 1 足够。

---

## 四、为什么不把 ICS 解析放进砚

- 完整 RFC 5545（`VTIMEZONE`、`RRULE`、`EXDATE`、`RECURRENCE-ID`）在单片机上是一大坨代码，同社区项目为此写了 43 KB。
- 砚的固件只剩 871 KB 余量（裁字体后约 1.4 MB），不该花在解析上。
- 服务端是 Python，解析库、时区数据都现成——**把复杂度放在有资源的一侧**。
- 附带好处：将来小纸 Pico 复用同一个 `events.json`，一行解析都不用写。

砚只需一个极小的 JSON 数组解析（已有 `cJSON`），字段与我们现有 `/api/events` 完全一致。

---

## 五、设备能力模型（保留，用于 Tier 2 与内容适配）

```json
{"device":"A0B1C2D3E4F5","model":"zectrix-note4c","fw":"0.1.0",
 "cap":{"w":400,"h":300,"colors":4,"palette":["black","white","red","yellow"],
        "delivery":["events"],"refresh_s":25,"wake":["rtc","button"]}}
```

`refresh_s` 是策略字段：砚 25 秒全刷，一次误刷 ≈ 十次不刷的耗电；Kindle 是 Android，刷新成本可忽略；Pico 待测。**同一个服务端要按这个字段区别对待。**

---

## 六、唤醒与轮询

| 设备 | 现状 | 建议 |
|---|---|---|
| Kindle PW3 | 30 分钟，已稳定 | 保持不变 |
| 砚 | 无（睡眠定时器未接） | 30 分钟；**测试期可临时 5~10 分钟**便于观察 |
| Pico | 待定 | 30 分钟起 |

**测试期加速**：砚的间隔做成可配置（NVS 或 `cmd.json` 覆盖），方便上机时快速迭代；正式使用再调回 30 分钟。

---

## 七、失败与降级

| 情况 | 设备行为 |
|---|---|
| 连不上 Wi-Fi / 服务器 | **不画**，保留旧画面，按默认间隔重试 |
| `events.json` 拉取成功但摘要未变 | **不画**，直接睡 |
| 摘要变了但解析失败 | 不画，保留旧画面，下周期重试 |
| 绘制失败 | 不重试（避免连刷），下周期再说 |
| 超过 3 天未成功刷新 | 强制重画一次（洗残影） |

原则：**宁可显示旧内容，也不要显示半张图。**

---

## 八、安全

- 全站已是 HTTPS（证书由 acme 自动续）。
- `events.json` 与 `cmd.json` 若放公开路径，**任何知道 URL 的人都能读**。日程内容属于隐私，必须至少做到：
  - 放在不可枚举的随机路径（弱），或
  - nginx `auth_basic`（简单可靠），或
  - 设备带一个固定 token（`X-Device-Token`，nginx `map` 校验）
- **建议用 token 校验**：砚在 NVS 里存一个 32 位 token，`events.json` 与 `cmd.json` 都校验。代价是几行 nginx 配置 + 设备侧加一个头。
- 现有 `/k/cmd` 是公开的 4 字节文件，风险低，但**日程 JSON 不能这么放**。

---

## 九、部署

- 目标：这台 VPS（已验证可 SSH：`ubuntu@lawdn.cn`，密钥 `~/.ssh/id_rsa_lhins`）。
- 转换器：`/home/ubuntu/yan-bridge/`，systemd timer 每 5 分钟，或 nginx `fastcgi` 按需生成。
- 产物：`/var/www/html/k/yan/events.json`、`/var/www/html/k/cmd.json`。
- 日志：沿用 `klog` 格式，单独 `/var/log/nginx/yan.log`，便于统计设备行为。

---

## 十、阶段

| 阶段 | 内容 | 依赖 |
|---|---|---|
| 1 | VPS 上写转换器，产出 `events.json`（先用本地测试数据） | 否 |
| 2 | 砚接定时唤醒 + 拉 `events.json` + 摘要比对 + 不画就睡 | **需真机** |
| 3 | 加 token 鉴权 | 否 |
| 4 | 接入 Pico | 是 |
| 5 | Kindle App 是否迁移到统一协议（可选，需改 App） | 是 |

---

## 十一、已解决 / 未决

**已解决**

- 第三台设备 = Kindle PW3，跑自研 Android App（`law-calendar` 2.6），30 分钟轮询 CalDAV + 读 `X-Kindle-Cmd`。
- 服务器 = `lawdn.cn` VPS，已跑 Radicale + nginx，SSH 可达。
- 签到间隔 = 30 分钟，测试期可缩短。

**未决**

1. 砚走 Tier 1（静态文件）还是直接上 Tier 2（checkin 服务）？
2. `events.json` 的鉴权方式：token / basic auth / 不可枚举路径。
3. Kindle App 将来是否统一到同一协议（要改 App，成本高）。
4. 砚的 BLE 保留（已定），用途待研究。
