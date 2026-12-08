/*
 * Copyright (c) 2026, Altera Corporation.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/fs/fs.h>
#include <zephyr/logging/log.h>
#include <zephyr/mgmt/fpga_mgr/fs_loader.h>
#include <zephyr/sys/util.h>

LOG_MODULE_DECLARE(fpga_mgr, CONFIG_FPGA_MGR_LOG_LEVEL);

int fpga_mgr_fs_open(struct fpga_mgr_loader *ldr, size_t *size)
{
	struct fpga_mgr_fs_loader *fs = CONTAINER_OF(ldr, struct fpga_mgr_fs_loader, loader);
	struct fs_dirent entry;
	int err;

	err = fs_stat(fs->path, &entry);
	if (err != 0) {
		LOG_ERR("%s: no bitstream file (%d)", fs->path, err);
		return err;
	}

	if ((entry.type != FS_DIR_ENTRY_FILE) || (entry.size == 0U)) {
		LOG_ERR("%s: not a bitstream file", fs->path);
		return -ENOEXEC;
	}

	fs_file_t_init(&fs->file);

	err = fs_open(&fs->file, fs->path, FS_O_READ);
	if (err != 0) {
		LOG_ERR("%s: open failed (%d)", fs->path, err);
		return err;
	}

	*size = entry.size;

	return 0;
}

int fpga_mgr_fs_read(struct fpga_mgr_loader *ldr, void *buf, size_t len)
{
	struct fpga_mgr_fs_loader *fs = CONTAINER_OF(ldr, struct fpga_mgr_fs_loader, loader);
	uint8_t *dst = buf;
	size_t pos = 0;

	while (pos < len) {
		ssize_t n = fs_read(&fs->file, &dst[pos], len - pos);

		if (n < 0) {
			return (int)n;
		}

		if (n == 0) {
			return -EIO;
		}

		pos += (size_t)n;
	}

	return 0;
}

void fpga_mgr_fs_close(struct fpga_mgr_loader *ldr)
{
	struct fpga_mgr_fs_loader *fs = CONTAINER_OF(ldr, struct fpga_mgr_fs_loader, loader);

	(void)fs_close(&fs->file);
}
