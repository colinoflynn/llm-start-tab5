# sleep_alarm: the RX8130 clock chip's alarm, light/deep sleep, power-off, battery.
idf_component_register(
    SRCS "sleep_alarm.c"
    REQUIRES tab5_core
    PRIV_REQUIRES esp_driver_gpio esp_driver_i2c espressif__m5stack_tab5 espressif__esp_io_expander esp_timer esp_hw_support
    WHOLE_ARCHIVE
)
