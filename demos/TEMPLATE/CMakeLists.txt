# The demo itself, as an ESP-IDF component named after this folder.
# WHOLE_ARCHIVE is required: nothing calls the demo by name, it registers
# itself (TAB5_DEMO in the .c file), and without it the linker drops it.
# Add tab5_wifi to REQUIRES if you use Wi-Fi; add IDF components you include
# (e.g. esp_http_client) too. Registry components go in idf_component.yml.
idf_component_register(
    SRCS "TEMPLATE.c"
    REQUIRES tab5_core
    WHOLE_ARCHIVE
)
