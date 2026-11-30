# camera demo (see README.md). WHOLE_ARCHIVE keeps the self-registering demo in the build.
idf_component_register(
    SRCS "camera.c"
    REQUIRES tab5_core tab5_camera tab5_storage
    WHOLE_ARCHIVE
)
