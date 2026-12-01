idf_component_register(
    SRCS "main.cc" "tv.c" "osd.c" "battery.c" "ota.c"
    INCLUDE_DIRS "."
    REQUIRES
        esp_wifi
        esp_netif
        nvs_flash
        esp_event
        esp_lcd
        esp_adc
        esp_driver_spi
        esp_driver_gpio
        esp_driver_i2s
        esp_timer
        esp_new_jpeg
        esp_http_client
        esp_http_server
        app_update
        esp_psram
)
