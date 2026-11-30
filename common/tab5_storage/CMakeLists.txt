# tab5_storage: "where do my files go?" for every demo.
# microSD card (when one is inserted) at /sdcard, the internal flash area
# (partition "storage" in partitions.csv) at /storage, and the "fs" remote
# command that tools/files.py uses to copy files over the USB cable.
# WHOLE_ARCHIVE: the remote command registers itself from a constructor.
idf_component_register(
    SRCS "src/storage.c" "src/remote_fs.c"
    INCLUDE_DIRS "include"
    REQUIRES tab5_core fatfs sdmmc
    PRIV_REQUIRES wear_levelling esp_driver_sdmmc esp_driver_usb_serial_jtag esp_rom espressif__m5stack_tab5 esp_partition
    WHOLE_ARCHIVE
)
