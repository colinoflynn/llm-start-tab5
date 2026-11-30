# AI detect demo: people / faces / cats found by small neural networks running
# on the Tab5 itself (Espressif esp-dl + their detection models, see idf_component.yml).
idf_component_register(
    SRCS "ai_detect.c" "detect.cpp"
    INCLUDE_DIRS "."
    REQUIRES tab5_core tab5_net tab5_wifi tab5_camera
    PRIV_REQUIRES esp_timer nvs_flash
    LDFRAGMENTS "linker.lf"
    WHOLE_ARCHIVE
)
