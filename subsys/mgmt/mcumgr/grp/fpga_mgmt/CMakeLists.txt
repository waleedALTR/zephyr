# Copyright (c) 2026, Altera Corporation.
# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_sources(src/fpga_mgmt.c)

# Only the image header layout is taken from the MCUboot module
zephyr_library_include_directories(
  ${ZEPHYR_MCUBOOT_MODULE_DIR}/boot/bootutil/include
  ${ZEPHYR_MCUBOOT_MODULE_DIR}/boot/zephyr/include
)
