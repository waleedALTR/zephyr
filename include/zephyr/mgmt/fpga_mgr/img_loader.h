/*
 * Copyright (c) 2026, Altera Corporation.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @ingroup fpga_mgr
 * @brief Bitstream loader for FPGA images in flash partitions.
 */

#ifndef ZEPHYR_INCLUDE_MGMT_FPGA_MGR_IMG_LOADER_H_
#define ZEPHYR_INCLUDE_MGMT_FPGA_MGR_IMG_LOADER_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/mgmt/fpga_mgr/fpga_mgr.h>
#include <zephyr/storage/flash_map.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @addtogroup fpga_mgr
 * @{
 */

/** Size in bytes of the SHA-256 hash of an FPGA image */
#define FPGA_MGR_IMG_HASH_SIZE 32

/**
 * Type of the TLV that marks an image as an FPGA image, which tells it from an
 * application image: "FP" in ASCII. It is one of the protected TLVs, where
 * imgtool puts it with `--custom-tlv`, and its value is not interpreted.
 */
#define FPGA_MGR_IMG_TLV_BITSTREAM 0x4650U

/** Number of FPGA slots a board can define */
#define FPGA_MGR_IMG_SLOT_COUNT 4

/**
 * @brief Image loader, with CONFIG_FPGA_MGR_LOADER_IMG
 *
 * Loads the bitstream of an FPGA image in a flash partition. An FPGA image
 * is a bitstream as the payload of an MCUboot image, as written by imgtool,
 * so the partition needs no file system to record the bitstream size. It is
 * marked by the #FPGA_MGR_IMG_TLV_BITSTREAM TLV; an image without it, such as
 * an application image, is not an FPGA image. The image header and, with
 * CONFIG_FPGA_MGR_LOADER_IMG_VERIFY_SHA256, the SHA-256 hash TLV are checked
 * when the bitstream is opened; signatures are not verified. With
 * CONFIG_FPGA_MGR_LOADER_IMG_VERSION_MAJOR set, an image with another major
 * version is not opened, and fpga_mgr_load() returns -EPROTONOSUPPORT.
 */
struct fpga_mgr_img_loader {
	/** Bitstream loader */
	struct fpga_mgr_loader loader;

	/** @cond INTERNAL_HIDDEN */
	uint8_t area_id;
	const struct flash_area *fa;
	uint32_t off;
	/** @endcond */
};

/** FPGA image in a flash partition, as described by its header and TLV area */
struct fpga_mgr_img_info {
	/** Major version */
	uint8_t ver_major;
	/** Minor version */
	uint8_t ver_minor;
	/** Revision */
	uint16_t ver_revision;
	/** Build number */
	uint32_t ver_build;
	/** Bitstream size in bytes */
	uint32_t size;
	/** Value of the SHA-256 TLV */
	uint8_t hash[FPGA_MGR_IMG_HASH_SIZE];
};

/** @cond INTERNAL_HIDDEN */
int fpga_mgr_img_open(struct fpga_mgr_loader *ldr, size_t *size);
int fpga_mgr_img_read(struct fpga_mgr_loader *ldr, void *buf, size_t len);
void fpga_mgr_img_close(struct fpga_mgr_loader *ldr);
/** @endcond */

/**
 * @brief Initializer of an image loader
 *
 * @param _area_id Flash area ID of the partition that holds the FPGA image.
 */
#define FPGA_MGR_IMG_LOADER(_area_id)                                                              \
	{                                                                                          \
		.loader = {                                                                        \
			.open = fpga_mgr_img_open,                                                 \
			.read = fpga_mgr_img_read,                                                 \
			.close = fpga_mgr_img_close,                                               \
		},                                                                                 \
		.area_id = (_area_id),                                                             \
	}

/**
 * @brief Read the description of an FPGA image in a flash partition
 *
 * Checks the image header as the image loader does and reads the version,
 * the bitstream size and the SHA-256 TLV. With @p verify and
 * CONFIG_FPGA_MGR_LOADER_IMG_VERIFY_SHA256, the image is also hashed and
 * compared with the TLV. Nothing is loaded into the FPGA.
 *
 * @param area_id Flash area ID of the partition.
 * @param verify Check the image hash.
 * @param info Set to the description of the image.
 *
 * @retval 0 The partition holds a valid FPGA image.
 * @retval -ENOEXEC No valid image header, or an encrypted or compressed image.
 * @retval -EBADMSG No valid TLV area or no SHA-256 TLV in the image.
 * @retval -EILSEQ Image hash mismatch.
 * @retval -errno Other negative errno code from the flash.
 */
int fpga_mgr_img_info(uint8_t area_id, bool verify, struct fpga_mgr_img_info *info);

/**
 * @brief Get the flash area of an FPGA slot
 *
 * The FPGA slots are the flash partitions with the devicetree node labels
 * fpga_slot0_partition to fpga_slot3_partition.
 *
 * @param slot FPGA slot number.
 *
 * @retval area_id Flash area ID of the partition, 0 or greater.
 * @retval -ENOENT The board has no such FPGA slot.
 */
int fpga_mgr_img_slot_area_id(uint32_t slot);

/**
 * @brief Select the FPGA slot loaded at boot
 *
 * Checks the image in the slot as fpga_mgr_img_info() does, including its
 * hash with CONFIG_FPGA_MGR_LOADER_IMG_VERIFY_SHA256, and its major version
 * against CONFIG_FPGA_MGR_LOADER_IMG_VERSION_MAJOR, and stores the slot
 * number in the settings key fpga_mgr/boot_slot.
 * CONFIG_FPGA_MGR_LOAD_ON_BOOT loads the stored slot from the next boot on.
 * Nothing is loaded into the FPGA by this function.
 *
 * @param slot FPGA slot number.
 *
 * @retval 0 The slot is stored as the one loaded at boot.
 * @retval -ENOTSUP CONFIG_FPGA_MGR_LOADER_IMG_BOOT_SLOT is not enabled.
 * @retval -ENOENT The board has no such FPGA slot.
 * @retval -ENOEXEC No valid image header, or an encrypted or compressed image.
 * @retval -EBADMSG No valid TLV area or no SHA-256 TLV in the image.
 * @retval -EILSEQ Image hash mismatch.
 * @retval -EPROTONOSUPPORT The image has another major version than
 *                          CONFIG_FPGA_MGR_LOADER_IMG_VERSION_MAJOR.
 * @retval -errno Other negative errno code from the flash or the settings.
 */
int fpga_mgr_img_boot_slot_set(uint32_t slot);

/**
 * @brief Get the flash area loaded at boot
 *
 * With CONFIG_FPGA_MGR_LOADER_IMG_BOOT_SLOT this is the FPGA slot stored by
 * fpga_mgr_img_boot_slot_set(). Without the option, or when no slot of the
 * board is stored, it is the partition of the
 * zephyr,fpga-bitstream-partition chosen node.
 *
 * @retval area_id Flash area ID of the partition, 0 or greater.
 * @retval -ENOENT No slot is stored and the chosen node is not set.
 */
int fpga_mgr_img_boot_slot_area_id(void);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_MGMT_FPGA_MGR_IMG_LOADER_H_ */
