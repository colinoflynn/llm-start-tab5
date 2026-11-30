# Shared audio helper: microphones in, speaker out, through the Tab5 BSP
# (ES7210 microphone ADC + ES8388 speaker codec on one I2S bus).
# A demo uses it by adding tab5_audio to its REQUIRES.
idf_component_register(
    SRCS "src/tab5_audio.c" "src/audio_dsp.c" "src/audio_remote.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"
    REQUIRES tab5_core
    PRIV_REQUIRES espressif__m5stack_tab5 espressif__esp_codec_dev esp_driver_i2s esp_driver_i2c
)
