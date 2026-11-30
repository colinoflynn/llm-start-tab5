# Pine Drop: a tilt-steered downhill skiing game (one ESP-IDF component).
# WHOLE_ARCHIVE is required: nothing calls the demo by name, it registers
# itself (TAB5_DEMO in pine_drop.c), and without it the linker drops it.
#
# The tilt sensor (common/tab5_imu) is used when that helper is in the repo;
# without it the game still builds and plays with touch steering.
# Sound (common/tab5_audio) is OFF for now: on the bench board starting the
# audio helper stopped the board (BSP assert in bsp_audio_codec_microphone_init,
# ES7210 not answering). Turn it on with:  idf.py ... -DPINE_DROP_SOUND=1 build
set(_pd_requires tab5_core esp_driver_ppa esp_timer nvs_flash)
set(_pd_defs "")
set(_pd_helpers tab5_imu)
if(PINE_DROP_SOUND)
    list(APPEND _pd_helpers tab5_audio)
endif()
foreach(_helper ${_pd_helpers})
    if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/../../common/${_helper}/CMakeLists.txt")
        list(APPEND _pd_requires ${_helper})
        string(TOUPPER "${_helper}" _up)
        list(APPEND _pd_defs "PD_HAVE_${_up}=1")
    endif()
endforeach()

idf_component_register(
    SRCS "pine_drop.c" "pd_gfx.c" "pd_art.c" "pd_world.c" "pd_3d.c"
    REQUIRES ${_pd_requires}
    WHOLE_ARCHIVE
)
target_compile_definitions(${COMPONENT_LIB} PRIVATE ${_pd_defs})
target_compile_options(${COMPONENT_LIB} PRIVATE -O2)
