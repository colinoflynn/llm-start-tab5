# sd_files: file browser for the microSD card and the internal storage.
idf_component_register(
    SRCS "sd_files.c"
    REQUIRES tab5_core tab5_storage
    PRIV_REQUIRES esp_driver_jpeg esp_timer
    WHOLE_ARCHIVE
)
