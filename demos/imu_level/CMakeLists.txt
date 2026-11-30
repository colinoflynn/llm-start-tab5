# imu_level demo (see README.md). WHOLE_ARCHIVE keeps the self-registering demo in the build.
idf_component_register(
    SRCS "imu_level.c"
    REQUIRES tab5_core tab5_imu
    WHOLE_ARCHIVE
)
