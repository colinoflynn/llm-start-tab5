# The demo as an ESP-IDF component. WHOLE_ARCHIVE: it registers itself with
# TAB5_DEMO and nothing calls it by name, so the linker must keep it.
idf_component_register(
    SRCS "sound_meter.c"
    REQUIRES tab5_core tab5_audio esp_timer
    WHOLE_ARCHIVE
)
