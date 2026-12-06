idf_component_register(
    SRCS
        "main.cc"
        "board.cc"
        "rtc.cc"
        "epd.cc"
        "canvas.cc"
        "font.cc"
        "font_16.cc"
        "font_24.cc"
        "font_12.cc"
        "store.cc"
        "ui.cc"
        "power.cc"
        "net.cc"
        "ical.cc"
        "server_cert.cc"
    INCLUDE_DIRS
        "."
    REQUIRES
        esp_driver_gpio
        esp_driver_i2c
        esp_driver_spi
        esp_pm
        esp_timer
        esp_netif
        esp_adc
        esp_http_client
        esp_http_server
        mbedtls
        esp_wifi
        espressif__cjson
        nvs_flash
        spiffs
        spi_flash
)

# 字体与日程结构体较大，但都不在栈上：
#   font_*_bitmap 在 .rodata，frame_ 与 events_ 都是静态存储
target_compile_options(${COMPONENT_LIB} PRIVATE
    -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
)
