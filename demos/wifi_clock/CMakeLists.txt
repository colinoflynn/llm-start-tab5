# The demo itself, as an ESP-IDF component named after this folder.
# WHOLE_ARCHIVE is required: nothing calls the demo by name, it registers
# itself (TAB5_DEMO in the .c file), and without it the linker drops it.
idf_component_register(
    SRCS "wifi_clock.c"
    REQUIRES tab5_core tab5_wifi
    WHOLE_ARCHIVE
)
