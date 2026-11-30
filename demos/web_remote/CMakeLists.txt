# The demo itself, as an ESP-IDF component named after this folder.
# WHOLE_ARCHIVE is required: the demo registers itself (TAB5_DEMO), nothing
# calls it by name, and without it the linker would drop it.
# page.html is compiled in (EMBED_FILES): edit it and rebuild.
idf_component_register(
    SRCS "web_remote.c"
    REQUIRES tab5_core tab5_wifi tab5_net tab5_imu esp_timer
    EMBED_FILES "page.html"
    WHOLE_ARCHIVE
)
