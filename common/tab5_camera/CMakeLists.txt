# tab5_camera: the camera helper every camera demo uses (start/stop, frames,
# live preview, JPEG, greyscale, test-picture injection, "cam" remote command).
# WHOLE_ARCHIVE: the remote command registers itself from a constructor.
idf_component_register(
    SRCS "src/camera.c" "src/img.c" "src/preview.c" "src/remote_cam.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"
    REQUIRES tab5_core lvgl__lvgl
    PRIV_REQUIRES espressif__m5stack_tab5 espressif__esp_video esp_driver_jpeg esp_driver_ppa
                  esp_driver_usb_serial_jtag esp_mm esp_rom esp_timer nvs_flash
    WHOLE_ARCHIVE
)
# Pixel loops are memory bound; -O2 is the project default already.
