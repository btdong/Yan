# 砚（Yan）首次上机清单

> 设备到手后按顺序做，**不要跳步**。第 1 步是唯一的救命绳。

---

## 0. 到货先验机（别急着刷）

1. **不开机先看外观**：屏幕有无压痕、裂纹；背面有没有 RTC 纽扣电池座（这条影响"定时唤醒"方案）
2. **原厂固件先跑一遍**：开机、按键、Wi-Fi 配网、传图，确认硬件本身没坏
3. **记录原厂行为**：开机耗时、刷新耗时（秒表掐）、按键手感、四色显示效果
   - 这些是之后判断"是我们刷坏了还是本来这样"的基线
4. **7 天无理由期内**：先别刷。原厂固件留着，退货时干净

---

## 1. 备份原厂 Flash（**最重要，一条命令**）

```bash
# 需要设备进入下载模式：按住 BOOT 再插 USB，或按住 BOOT 点一下 RST
esptool.py --chip esp32s3 -p COM3 -b 460800 read_flash 0 0x1000000 backup_16m_原厂.bin
```

**验证备份**（不做这步等于没备份）：
```bash
esptool.py --chip esp32s3 image_info backup_16m_原厂.bin   # 能读出分区表
ls -l backup_16m_原厂.bin                                   # 应为 16777216 字节
```

**把备份文件复制到两个地方**（本地 + 网盘/另一块盘）。这一个文件是"白屏/变砖"的唯一解药。

> ⚠️ 常见错误：只备份到同一个盘，或者备份完成没验证就开刷。要救砖时才发现文件是 0 字节。

---

## 2. 环境自检（刷之前先确认工具链是好的）

```bash
idf.py --version              # 应显示 v6.0.x
idf.py set-target esp32s3     # 生成 sdkconfig
```

**先编一次空白工程**，确认工具链正常，别拿正式工程试错。

---

## 3. 编译我们的固件

```bash
cd C:/yan/ref-firmware/firmware
idf.py set-target esp32s3
idf.py build
```

**关键检查点**：
- 固件大小 **必须 < 3.94MB**（ota 槽上限）。超了要改分区表，别硬来
- 有没有警告说 `CONFIG_BT_BLUEDROID_ENABLED` 未定义 → BLE 模块会整体编译失败

---

## 4. 刷机

```bash
idf.py -p COM3 flash monitor
```

**第一次建议只刷 app**，不要 `erase_flash`（会连 NVS 里的 Wi-Fi 凭据和 assets 一起清掉）。

---

## 5. 逐项验收（按这个顺序，失败就停）

| # | 检查项 | 预期 | 失败说明 |
|---|---|---|---|
| 1 | 能开机出图 | 首屏正常显示 | 白屏 → 立刻回滚（见第 6 节） |
| 2 | 四色是否正确 | 红/黄不是脏色 | 颜色错乱 → 驱动/波形问题 |
| 3 | 按键 | 上/下/BOOT 都有响应 | 无响应 → 引脚定义错 |
| 4 | 日程页 | 三视图能切换 | 崩溃 → 看串口日志 |
| 5 | **整屏刷新耗时** | **记录到 0.1 秒** | 这是后续所有优化的基线 |
| 6 | 深睡 | 30 分钟后睡下（测电流） | 睡不下 → `CHARGE_GPIO_AFFECT_SLEEP` 相关 |
| 7 | 唤醒 | 按 BOOT 能醒 | 醒不来 → ext0 配置错 |
| 8 | **HTTP 控制** | `python tools/http_control.py --host <IP> status` 有 JSON 返回 | 401 → 配对码不对；超时 → httpd 没起 |
| 8b | **取配对码** | 串口日志搜 `Control pairing code generated` | 没有 → NVS 写入失败 |
| 9 | BLE 命令 | `ble_control.py status` 有返回 | 无返回 → GATT handle 数不对 |
| 10 | HTTP | 浏览器能开 `http://设备IP/` | 打不开 → httpd 没起 |
| 11 | 日程推送 | `push_schedule.py` 能写入 | 失败 → SPIFFS 挂载问题 |
| 12 | **OTA + 回滚** | 刷个坏镜像能自动退回 | **这条不过，OTA 不许日常使用** |

> **第 5 项特别重要**：同期项目 `fiedoruk/emini-home` 在真机 NOTE4C 上实测**整屏刷新 25 秒**（USB 供电，README「Status」段）。
> 我们固件里 `kFourColorSampleIntervalMs = 12000`（`custom_lcd_display.cc:31`）是按 10~12 秒估的。
> 如果实测确实接近 25 秒，把它改成 25000~30000，并同步修改 `HANDOFF.md` 里 OTA 观察窗口与心跳节拍的假设。
> **不要凭估算改，先量再改。**

**每步都记下来**：现象、日志、耗时。这份记录比代码更值钱——它是唯一能区分"代码错"和"我操作错"的东西。

---

## 6. 白屏 / 不开机怎么救

**按代价从低到高：**

1. **重新刷一次**（可能是刷写中途失败）
   ```bash
   idf.py -p COM3 flash
   ```
2. **擦掉重刷**（清掉可能损坏的 otadata / NVS）
   ```bash
   idf.py -p COM3 erase-flash
   idf.py -p COM3 flash
   ```
3. **回滚到备份**（前面白屏但 bootloader 还活着）
   ```bash
   esptool.py --chip esp32s3 -p COM3 -b 460800 write_flash 0x0 backup_16m_原厂.bin
   ```
4. **进不了下载模式**：按住 BOOT → 插 USB → 松开 BOOT，再试。仍不行说明是硬件问题，走售后

**判断"哪种砖"：**
- 串口有输出、但屏幕白 → **软件问题，能救**
- 串口完全无输出、按键无反应 → 可能供电/硬件，先换线换口

---

## 7. 刷机后必做的两件事

1. **重新配网**（Wi-Fi 凭据在 NVS，如果擦过就没了）
2. **重新推日程**（assets 分区若被清空）
   ```bash
   python tools/push_schedule.py --host <设备IP> --ics 你的日历.ics
   ```

---

## 附：明天到货第一时间要看的三件事

这三条只有实物能回答，直接影响代码方案：

1. **背面有没有 RTC 纽扣电池** → 没有的话断电就丢时间，定时唤醒要靠 SNTP 重校
2. **低温下刷新表现**（如果室温低） → 决定要不要加温度补偿
3. **NFC 场检测实测**：手机贴上去，量 GPIO7 电平有没有变化 → 验证"碰一碰唤醒"这条路通不通
