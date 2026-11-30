# tab5_camera: the camera helper every camera demo uses (start/stop, frames,
# live preview, JPEG, greyscale, test-picture injection, "cam" remote command).
# WHOLE_ARCHIVE: the remote command registers itself from a constructor.
idf_component_register(
    SRCS "src/camera.c" "src/img.c" "src/preview.c" "src/remote_cam.c" "src/ccm_fit.c" "src/awb.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"
    REQUIRES tab5_core lvgl__lvgl
    PRIV_REQUIRES espressif__m5stack_tab5 espressif__esp_video esp_driver_jpeg esp_driver_ppa
                  esp_driver_usb_serial_jtag esp_driver_isp hal espressif__esp_ipa esp_mm esp_rom esp_timer nvs_flash
    WHOLE_ARCHIVE
)
# Pixel loops are memory bound; -O2 is the project default already.

# Colour matrix fitting (src/ccm_fit.c): esp_video's calls of the ISP driver's
# esp_isp_ccm_configure() go to __wrap_esp_isp_ccm_configure() first, which keeps
# the matrix inside the hardware range instead of letting the driver refuse it
# (P4 < v3.0: white balance lives in that matrix). Linker option only: no
# managed component is changed.
# The IPA calls (esp_ipa_pipeline_init / _process) are wrapped too: src/awb.c
# replaces the IPA's white-balance gains and colour matrix with ours (P4 < v3.0).
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_isp_ccm_configure"
                      "-Wl,--wrap=esp_ipa_pipeline_process" "-Wl,--wrap=esp_ipa_pipeline_init")
