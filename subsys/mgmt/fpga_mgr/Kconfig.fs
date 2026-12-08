# Copyright (c) 2026, Altera Corporation.
# SPDX-License-Identifier: Apache-2.0

config FPGA_MGR_LOADER_FS
	bool "File system loader"
	default y
	depends on FILE_SYSTEM
	help
	  Enable FPGA_MGR_LOADER_FS, which loads a bitstream file from a
	  mounted file system, for example on an SD card or eMMC. The file
	  holds the bitstream as is; its size is the bitstream size.

if FPGA_MGR_LOADER_FS

config FPGA_MGR_LOADER_FS_BOOT_FILE
	string "Bitstream file loaded at boot"
	default "/SD:/bitstream.bin"
	depends on FPGA_MGR_LOAD_ON_BOOT_FS
	help
	  Absolute path of the bitstream file that FPGA_MGR_LOAD_ON_BOOT
	  loads. Its file system must be mounted before
	  FPGA_MGR_LOAD_ON_BOOT_PRIORITY, for example as an automounted
	  zephyr,fstab entry.

endif # FPGA_MGR_LOADER_FS
