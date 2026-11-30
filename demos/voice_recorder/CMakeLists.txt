# The demo as an ESP-IDF component. WHOLE_ARCHIVE: it registers itself with
# TAB5_DEMO and nothing calls it by name, so the linker must keep it.
idf_component_register(
    SRCS "voice_recorder.c"
    REQUIRES tab5_core tab5_audio tab5_storage esp_timer
    WHOLE_ARCHIVE
)
