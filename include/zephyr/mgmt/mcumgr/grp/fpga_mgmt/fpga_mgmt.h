/*
 * Copyright (c) 2026, Altera Corporation.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_MGMT_MCUMGR_GRP_FPGA_MGMT_FPGA_MGMT_H_
#define ZEPHYR_INCLUDE_MGMT_MCUMGR_GRP_FPGA_MGMT_FPGA_MGMT_H_

/**
 * @brief MCUmgr FPGA Management API
 * @defgroup mcumgr_fpga_mgmt FPGA Management
 * @ingroup mcumgr_mgmt_api
 * @{
 */

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @name Command IDs for the FPGA management group
 * @{
 */
#define FPGA_MGMT_GRP_ID_UPLOAD 0 /**< Write an image to an FPGA slot */
#define FPGA_MGMT_GRP_ID_LIST   1 /**< List the FPGA slots and their images */
#define FPGA_MGMT_GRP_ID_ERASE  2 /**< Erase an FPGA slot */
#define FPGA_MGMT_GRP_ID_LOAD   3 /**< Load the image in an FPGA slot into the FPGA */
#define FPGA_MGMT_GRP_ID_STATUS 4 /**< Read the FPGA status */
#define FPGA_MGMT_GRP_ID_BOOT   5 /**< Select the FPGA slot loaded at boot */
/** @} */

/**
 * Command result codes for the FPGA management group.
 */
enum fpga_mgmt_grp_err_code_t {
	/** No error, this is implied if there is no ret value in the response */
	FPGA_MGMT_GRP_ERR_OK = 0,

	/** Unknown error occurred. */
	FPGA_MGMT_GRP_ERR_UNKNOWN,

	/** The FPGA slot does not exist. */
	FPGA_MGMT_GRP_ERR_INVALID_SLOT,

	/** The image length is missing or larger than the FPGA slot. */
	FPGA_MGMT_GRP_ERR_INVALID_LENGTH,

	/** The slot holds no valid FPGA image, or the upload does not start with an image
	 *  header.
	 */
	FPGA_MGMT_GRP_ERR_INVALID_IMAGE,

	/** The image hash does not match its SHA-256 TLV. */
	FPGA_MGMT_GRP_ERR_INVALID_HASH,

	/** Opening the flash area of the FPGA slot failed. */
	FPGA_MGMT_GRP_ERR_FLASH_OPEN_FAILED,

	/** Writing to the FPGA slot failed. */
	FPGA_MGMT_GRP_ERR_FLASH_WRITE_FAILED,

	/** Erasing the FPGA slot failed. */
	FPGA_MGMT_GRP_ERR_FLASH_ERASE_FAILED,

	/** An upload to the FPGA slot is in progress. */
	FPGA_MGMT_GRP_ERR_BUSY,

	/** The FPGA device is not ready. */
	FPGA_MGMT_GRP_ERR_FPGA_NOT_READY,

	/** The FPGA driver failed to load the bitstream. */
	FPGA_MGMT_GRP_ERR_LOAD_FAILED,

	/** Storing the FPGA slot loaded at boot failed. */
	FPGA_MGMT_GRP_ERR_BOOT_SLOT_FAILED,

	/** The image has another major version than the application accepts. */
	FPGA_MGMT_GRP_ERR_INCOMPATIBLE_IMAGE,

	/** The FPGA slot holds the image loaded at boot and another slot can be selected. */
	FPGA_MGMT_GRP_ERR_BOOT_SLOT_PROTECTED,
};

#ifdef __cplusplus
}
#endif

/**
 * @}
 */

#endif /* ZEPHYR_INCLUDE_MGMT_MCUMGR_GRP_FPGA_MGMT_FPGA_MGMT_H_ */
