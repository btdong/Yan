# 砚（Yan）固件空间审计

审计时间：2026-12-01　对象：`yan.bin` = **3,257,584 B**（`0x31b4f0`）
OTA 槽容量 **4,128,768 B**（`0x3f0000`），占用 **78.9%**，余 **871,184 B**

方法：解析 `build/yan.map` 中每个归档对象的实际链接体积，按段类型分 flash / RAM。表格数字为**实际进固件**的量，不是源码体积。

---

## 一、flash 占用排行（前 18 项）

| 归档 | flash | 说明 |
|---|---:|---|
| `lib78__xiaozhi-fonts.a` | **873.6 KB** | 中文字库，最大单项 |
| `liblvgl__lvgl.a` | 299.6 KB | LVGL 图形库 |
| `libstdc++.a` | 283.9 KB | C++ 标准库 |
| `libbt.a` | 277.2 KB | Bluedroid 主机协议栈 |
| `libmain.a` | 269.7 KB | 我们的代码 + 上游 main |
| `libbtdm_app.a` | 232.7 KB | 蓝牙控制器固件（S3 用 C3 那套） |
| `libmesh.a` | 214.2 KB | **Wi-Fi Mesh**（`esp_mesh_*`，非蓝牙 Mesh），随 esp_wifi 一起提供并已被链接 |
| `libesp_stdio.a` | 200.6 KB | stdio / 格式化 |
| `libnet80211.a` | 200.4 KB | Wi-Fi 底层（必需） |
| `lib78__esp-opus.a` | **178.0 KB** | Opus 音频编解码（我们不用音频） |
| `libmbed-builtin.a` | 115.0 KB | PSA / mbedTLS 内置算法 |
| `libmbedtls.a` | 98.8 KB | mbedTLS（HTTPS OTA 需要） |
| `lib78__esp-wifi-connect.a` | 98.5 KB | Wi-Fi 配网 |
| `liblwip.a` | 94.0 KB | TCP/IP |
| `libwpa_supplicant.a` | 89.7 KB | WPA（必需） |
| `libpp.a` | 53.9 KB | Wi-Fi 协议处理 |
| `libtfpsacrypto.a` | 49.1 KB | PSA Crypto |
| `libesp_hw_support.a` | 40.5 KB | — |

## 二、字体拆开看（最大的可回收项）

| 字体文件 | flash | 用在哪 |
|---|---:|---|
| `SourceHanSansSC_Medium_slim` | **548.4 KB** | 只用于**标题**（`schedule_renderer.cc:129` `title_font_`） |
| `SourceHanSansSC_Regular_slim` | **316.5 KB** | 正文、地点、备注 |
| `font_zectrix_48_1` / `16_1` | 6.1 KB | 图标 |
| `fa_settings_16` / `weather_icons_*` | 2.5 KB | 图标 |

**结论**：为了标题粗一点，付了 **548 KB**——占整个固件的 17%。改成只用 Regular（标题靠字号区分，不靠字重），**一行代码换 548 KB**。

如果将来需要字重区分，正确做法是把 Medium 子集化到实际用到的字（GB2312 约 6763 字，16×16 点阵约 216 KB），而不是整份打包。

## 三、可以回收的空间（按风险排序）

| 项 | 可回收 | 风险 | 代价 |
|---|---:|---|---|
| **Medium 字体改用 Regular** | **548 KB** | 极低 | 标题不再加粗 |
| **Opus 编解码**（不接语音） | **178 KB** | 低 | 去掉音频编码路径 |
| **stdio 精简** `CONFIG_NEWLIB_NANO_FORMAT=y` | 50~150 KB（待实测） | 低 | `printf` 浮点精度/格式略降 |
| **BLE 协议栈**（控制已改 Wi-Fi） | **510 KB** | 中 | 删 4 对文件 + CMake + sdkconfig；上游那套 BLE 图片推送本就从未启用 |
| **LVGL** | 300 KB | 高 | 需重写显示初始化（上游 `custom_lcd_display.cc` 基于 lv_display） |
| **libstdc++ 异常/RTTI** | 100~200 KB（待实测） | 中 | 可能编译不过，需逐个改 |
| `libmesh.a` | 214 KB | **不建议动** | 已确认是 ESP Wi-Fi Mesh 的预编译库，被 esp_wifi 内部引用而拉入；无公开开关可单独剥离 |

**低风险三项合计约 780~880 KB**——几乎能让剩余空间翻倍（871 KB → 1.6 MB 以上），足够再放天气、提醒音、案卷摘要这类功能。

## 四、不建议动的

- **mbedTLS / PSA**：HTTPS OTA 与 SCH256 校验都在用，砍了就没法安全升级。
- **Wi-Fi 相关**（net80211 / wpa / lwip / pp）：这是数据面的地基。
- **`libmain.a`**：那是我们自己的功能。

## 五、先做哪一个

1. **字体（548 KB）**——一行改动，收益最大，且不牵动任何协议。
2. **Opus（178 KB）**——确认音频路径不用之后，从 CMake 与 `idf_component.yml` 摘掉。
3. **stdio 精简**——改一个 Kconfig，编译后对比体积即可。
4. BLE 与 LVGL 留到上机验证之后，因为都涉及行为变化。

**注意**：每次裁剪都要重新编译并记录 `yan.bin` 体积，禁止凭估算记账。
