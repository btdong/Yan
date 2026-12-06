cmake_minimum_required(VERSION 3.16)

# 砚（Yan）核心固件
#
# 只做三件事：把日程画到四色墨水屏上、能被局域网指挥、常在线不深睡。
#
# 不引入 LVGL widget / 语音 / Opus / 相册 / Wi-Fi Mesh / BLE。
# 注意：分区表预留了双 OTA 槽，但本版本尚未实现 OTA 逻辑，升级靠 USB 重烧。

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

project(yan)
