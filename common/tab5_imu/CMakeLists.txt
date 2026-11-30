# Tab5 motion sensor helper (BMI270 accelerometer + gyroscope). Header: tab5_imu.h
# The bmi270 driver comes with the BSP (espressif/m5stack_tab5 depends on it).
idf_component_register(
    SRCS "src/tab5_imu.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_timer
    PRIV_REQUIRES tab5_core espressif__m5stack_tab5 espressif__bmi270 esp_driver_i2c
)
