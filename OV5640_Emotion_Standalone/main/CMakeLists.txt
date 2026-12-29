idf_component_register(
    SRCS "main.cpp"
    INCLUDE_DIRS "."
    EMBED_TXTFILES "index.html"
    REQUIRES
        esp-tflite-micro
        esp-nn
        esp32-camera
        nvs_flash
        esp_wifi
        esp_event
        esp_netif
        esp_http_server
        esp_driver_tsens
        fatfs
        esp_driver_sdmmc
        sdmmc
        vfs
        app_update
        esp_app_format
        bootloader_support
        esp_timer
        driver
)
