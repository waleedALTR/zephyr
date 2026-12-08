/*
 * Copyright (c) 2026, Altera Corporation.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/fpga.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/mgmt/fpga_mgr/fpga_mgr.h>
#include <zephyr/mgmt/fpga_mgr/fs_loader.h>
#include <zephyr/mgmt/fpga_mgr/img_loader.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(fpga_mgr, CONFIG_FPGA_MGR_LOG_LEVEL);

/* The FPGA all bitstreams are loaded into */
static const struct device *const fpga_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_fpga));

/*
 * With bitstream streaming the buffer holds one chunk, otherwise the whole
 * bitstream.
 */
#if defined(CONFIG_FPGA_LOAD_STREAM)
#define LOAD_BUF_SIZE CONFIG_FPGA_LOAD_STREAM_BLOCK_SIZE
#else
#define LOAD_BUF_SIZE CONFIG_FPGA_MGR_BITSTREAM_BUF_SIZE
#endif

/*
 * fpga_load() takes its data as an array of 32-bit words. A driver whose
 * device reads the buffer itself asks for more than word alignment.
 */
static uint32_t load_buf[LOAD_BUF_SIZE / sizeof(uint32_t)]
	__aligned(CONFIG_FPGA_LOAD_BUFFER_ALIGNMENT);

BUILD_ASSERT((LOAD_BUF_SIZE % sizeof(uint32_t)) == 0,
	     "The load buffer size must be a multiple of 4");

/* Read the bitstream in chunks and pass each one to fpga_load() */
static int load_stream(struct fpga_mgr_loader *ldr, size_t size)
{
	bool read_failed = false;
	size_t off = 0U;
	size_t len;
	int err;

	while (true) {
		len = MIN(size - off, sizeof(load_buf));

		/* The last chunk can be empty */
		err = (len > 0U) ? ldr->read(ldr, load_buf, len) : 0;
		if (err != 0) {
			LOG_ERR("Bitstream read failed at offset %zu: %d", off, err);
			read_failed = true;
			break;
		}

		/* A chunk shorter than the buffer, which can be empty, is the last one */
		err = fpga_load(fpga_dev, load_buf, len);
		if ((err != 0) || (len < sizeof(load_buf))) {
			LOG_DBG("fpga_load() returned %d after %zu bytes", err, off + len);
			break;
		}

		off += len;
	}

	/* The driver has taken full chunks and expects more: an empty chunk ends the bitstream */
	if (read_failed && (off > 0U)) {
		(void)fpga_load(fpga_dev, load_buf, 0U);
	}

	return err;
}

/* Read the whole bitstream and pass it to fpga_load() in one call */
static int load_whole(struct fpga_mgr_loader *ldr, size_t size)
{
	int err;

	if (size > sizeof(load_buf)) {
		LOG_ERR("Bitstream of %zu bytes exceeds the buffer of %zu bytes", size,
			sizeof(load_buf));
		return -EFBIG;
	}

	err = ldr->read(ldr, load_buf, size);
	if (err != 0) {
		LOG_ERR("Bitstream read failed: %d", err);
		return err;
	}

	return fpga_load(fpga_dev, load_buf, size);
}

int fpga_mgr_load(struct fpga_mgr_loader *ldr)
{
	/* Serializes the loads: the load buffer */
	static K_MUTEX_DEFINE(load_lock);
	size_t size;
	int err;

	if (!device_is_ready(fpga_dev)) {
		LOG_ERR("%s is not ready", fpga_dev->name);
		return -ENODEV;
	}

	(void)k_mutex_lock(&load_lock, K_FOREVER);

	err = ldr->open(ldr, &size);
	if (err == 0) {
		LOG_INF("%s: loading %zu bytes", fpga_dev->name, size);

		err = IS_ENABLED(CONFIG_FPGA_LOAD_STREAM) ? load_stream(ldr, size)
							  : load_whole(ldr, size);
		ldr->close(ldr);
	}

	if ((err == 0) && (fpga_get_status(fpga_dev) != FPGA_STATUS_ACTIVE)) {
		LOG_ERR("%s is not active after the load", fpga_dev->name);
		err = -EIO;
	}

	k_mutex_unlock(&load_lock);

	return err;
}

#if defined(CONFIG_FPGA_MGR_LOAD_ON_BOOT)
static int fpga_mgr_boot_load(void)
{
#if defined(CONFIG_FPGA_MGR_LOAD_ON_BOOT_FS)
	struct fpga_mgr_fs_loader boot = FPGA_MGR_FS_LOADER(CONFIG_FPGA_MGR_LOADER_FS_BOOT_FILE);
#else
	struct fpga_mgr_img_loader boot =
		FPGA_MGR_IMG_LOADER((uint8_t)fpga_mgr_img_boot_slot_area_id());
#endif
	int err;

	err = fpga_mgr_load(&boot.loader);
	if (err != 0) {
		/* The system boots with the FPGA left as it was */
		LOG_ERR("%s: no bitstream loaded at boot (%d)", fpga_dev->name, err);
	} else {
		LOG_INF("%s configured at boot", fpga_dev->name);
	}

	return 0;
}

SYS_INIT(fpga_mgr_boot_load, APPLICATION, CONFIG_FPGA_MGR_LOAD_ON_BOOT_PRIORITY);
#endif /* CONFIG_FPGA_MGR_LOAD_ON_BOOT */
