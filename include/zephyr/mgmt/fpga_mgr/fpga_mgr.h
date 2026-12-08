/*
 * Copyright (c) 2026, Altera Corporation.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @ingroup fpga_mgr
 * @brief Load FPGA bitstreams from storage through bitstream loaders.
 */

#ifndef ZEPHYR_INCLUDE_MGMT_FPGA_MGR_FPGA_MGR_H_
#define ZEPHYR_INCLUDE_MGMT_FPGA_MGR_FPGA_MGR_H_

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief FPGA bitstream management
 * @defgroup fpga_mgr FPGA bitstream management
 * @ingroup os_services
 * @{
 */

/**
 * @brief Bitstream loader
 *
 * A loader gives fpga_mgr_load() access to one bitstream in storage. It is
 * the first member of a structure that holds the state of the loader, so an
 * operation finds that state with CONTAINER_OF(). The image and file system
 * loaders are provided; an application can define others.
 *
 * fpga_mgr_load() calls the operations of one loader at a time.
 */
struct fpga_mgr_loader {
	/**
	 * @brief Open and check the bitstream
	 *
	 * @param ldr Loader.
	 * @param size Set to the bitstream size in bytes.
	 *
	 * @retval 0 The bitstream is open.
	 * @retval -errno Negative errno code on failure; nothing is left open.
	 */
	int (*open)(struct fpga_mgr_loader *ldr, size_t *size);

	/**
	 * @brief Read the next bytes of the bitstream
	 *
	 * @param ldr Loader.
	 * @param buf Buffer for the data.
	 * @param len Number of bytes to read.
	 *
	 * @retval 0 All @p len bytes were read.
	 * @retval -errno Negative errno code on failure.
	 */
	int (*read)(struct fpga_mgr_loader *ldr, void *buf, size_t len);

	/**
	 * @brief Close the bitstream
	 *
	 * @param ldr Loader.
	 */
	void (*close)(struct fpga_mgr_loader *ldr);
};

/**
 * @brief Load a bitstream into the FPGA
 *
 * Opens the bitstream of the loader and passes it to the device of the
 * zephyr,fpga chosen node with fpga_load(). With CONFIG_FPGA_LOAD_STREAM
 * it is read and passed in chunks of CONFIG_FPGA_LOAD_STREAM_BLOCK_SIZE bytes and
 * is never held in memory as a whole. Otherwise it is read into a buffer of
 * CONFIG_FPGA_MGR_BITSTREAM_BUF_SIZE bytes and passed in one call. Loads
 * are serialized; the call blocks until the bitstream is loaded or the load
 * has failed.
 *
 * @param ldr Loader of the bitstream.
 *
 * @retval 0 The FPGA is configured with the bitstream.
 * @retval -ENODEV The FPGA device is not ready.
 * @retval -EIO The FPGA is not active after the load.
 * @retval -EFBIG Without CONFIG_FPGA_LOAD_STREAM, the bitstream is larger
 *                than the bitstream buffer.
 * @retval -errno Other negative errno code from the loader or from
 *                fpga_load().
 */
int fpga_mgr_load(struct fpga_mgr_loader *ldr);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_MGMT_FPGA_MGR_FPGA_MGR_H_ */
