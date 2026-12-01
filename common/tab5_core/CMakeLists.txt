idf_component_register(
    SRCS "src/app.c" "src/board.c" "src/remote.c" "src/rtc.c" "src/battery.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"
    LDFRAGMENTS "linker.lf"
    REQUIRES lvgl__lvgl espressif__m5stack_tab5 esp_timer
    PRIV_REQUIRES espressif__esp_lcd_touch espressif__esp_io_expander esp_app_format nvs_flash esp_driver_usb_serial_jtag esp_driver_i2c esp_lcd esp_mm esp_rom
)
