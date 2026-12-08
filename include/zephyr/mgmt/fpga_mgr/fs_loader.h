/*
 * Copyright (c) 2026, Altera Corporation.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @ingroup fpga_mgr
 * @brief Bitstream loader for bitstream files.
 */

#ifndef ZEPHYR_INCLUDE_MGMT_FPGA_MGR_FS_LOADER_H_
#define ZEPHYR_INCLUDE_MGMT_FPGA_MGR_FS_LOADER_H_

#include <zephyr/fs/fs.h>
#include <zephyr/mgmt/fpga_mgr/fpga_mgr.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @addtogroup fpga_mgr
 * @{
 */

/**
 * @brief File system loader, with CONFIG_FPGA_MGR_LOADER_FS
 *
 * Loads a bitstream file from a mounted file system. The file holds the
 * bitstream as is; its size is the bitstream size.
 */
struct fpga_mgr_fs_loader {
	/** Bitstream loader */
	struct fpga_mgr_loader loader;

	/** @cond INTERNAL_HIDDEN */
	const char *path;
	struct fs_file_t file;
	/** @endcond */
};

/** @cond INTERNAL_HIDDEN */
int fpga_mgr_fs_open(struct fpga_mgr_loader *ldr, size_t *size);
int fpga_mgr_fs_read(struct fpga_mgr_loader *ldr, void *buf, size_t len);
void fpga_mgr_fs_close(struct fpga_mgr_loader *ldr);
/** @endcond */

/**
 * @brief Initializer of a file system loader
 *
 * @param _path Absolute path of the bitstream file; the string must stay
 *              valid while the loader is used.
 */
#define FPGA_MGR_FS_LOADER(_path)                                                                  \
	{                                                                                          \
		.loader = {                                                                        \
			.open = fpga_mgr_fs_open,                                                  \
			.read = fpga_mgr_fs_read,                                                  \
			.close = fpga_mgr_fs_close,                                                \
		},                                                                                 \
		.path = (_path),                                                                   \
	}

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_MGMT_FPGA_MGR_FS_LOADER_H_ */
