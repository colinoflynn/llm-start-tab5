# sys_info: "what is in this thing" (chip, memory, board variant, partitions,
# benchmark) on screen, and as the `sysinfo` remote command (JSON).
idf_component_register(
    SRCS "sys_info.c" "info.c"
    REQUIRES tab5_core tab5_wifi tab5_storage
    PRIV_REQUIRES esp_psram spi_flash bootloader_support esp_partition nvs_flash efuse esp_hw_support esp_driver_i2c espressif__m5stack_tab5 espressif__esp_hosted esp_wifi esp_app_format esp_timer
    WHOLE_ARCHIVE
)
