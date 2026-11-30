# The demo itself, as an ESP-IDF component named after this folder.
# WHOLE_ARCHIVE is required: the demo registers itself (TAB5_DEMO), nothing
# calls it by name, and without it the linker would drop it.
# default_config.json is compiled in (EMBED_TXTFILES): the board used when no
# other configuration has been sent.
idf_component_register(
    SRCS "status_board.c"
    REQUIRES tab5_core tab5_wifi tab5_net tab5_storage mqtt esp_timer mbedtls
    EMBED_TXTFILES "default_config.json"
    WHOLE_ARCHIVE
)
