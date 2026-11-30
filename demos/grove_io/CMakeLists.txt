# grove_io demo (see README.md). WHOLE_ARCHIVE keeps the self-registering demo in the build.
idf_component_register(
    SRCS "grove_io.c"
    REQUIRES tab5_core
    PRIV_REQUIRES espressif__m5stack_tab5 esp_driver_gpio esp_driver_ledc esp_driver_i2c esp_adc esp_timer
    WHOLE_ARCHIVE
)
