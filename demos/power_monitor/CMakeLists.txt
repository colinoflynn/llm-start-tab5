# power_monitor demo (see README.md). WHOLE_ARCHIVE keeps the self-registering demo in the build.
idf_component_register(
    SRCS "power_monitor.c"
    REQUIRES tab5_core
    PRIV_REQUIRES espressif__m5stack_tab5 esp_driver_i2c
    WHOLE_ARCHIVE
)
