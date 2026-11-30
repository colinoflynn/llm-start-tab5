# motion_alarm demo (see README.md). WHOLE_ARCHIVE keeps the self-registering demo in the build.
idf_component_register(
    SRCS "motion_alarm.c"
    REQUIRES tab5_core tab5_camera tab5_storage tab5_wifi tab5_net tab5_audio nvs_flash
    WHOLE_ARCHIVE
)
