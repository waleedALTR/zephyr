/*
 * Copyright (c) 2026, Altera Corporation.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/mgmt/fpga_mgr/img_loader.h>
#include <zephyr/settings/settings.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <bootutil/image.h>

LOG_MODULE_DECLARE(fpga_mgr, CONFIG_FPGA_MGR_LOG_LEVEL);

/* Flash area ID of FPGA slot n, or -ENOENT when the board has no such slot */
#define FPGA_MGR_IMG_SLOT_AREA_ID(n)                                                               \
	COND_CODE_1(PARTITION_EXISTS(fpga_slot##n##_partition),                                    \
		    (PARTITION_ID(fpga_slot##n##_partition)), (-ENOENT))

/* Flash area ID loaded at boot when no FPGA slot is stored, or -ENOENT */
#define FPGA_MGR_IMG_BOOT_PARTITION_AREA_ID                                                        \
	COND_CODE_1(DT_HAS_CHOSEN(zephyr_fpga_bitstream_partition),                                \
		    (DT_PARTITION_ID(DT_CHOSEN(zephyr_fpga_bitstream_partition))),                 \
		    (-ENOENT))

/* Settings key of the FPGA slot loaded at boot, one byte */
#define FPGA_MGR_IMG_BOOT_SLOT_KEY "fpga_mgr/boot_slot"

struct fpga_mgr_img_layout {
	struct image_version ver;
	uint32_t hdr_size;
	uint32_t img_size;
	/* Header, bitstream and protected TLVs: the range the hash covers */
	uint32_t hashed_size;
};

/*
 * Find the TLV of a type in the TLV area at an offset, which starts with an info header of
 * the given magic, and give the offset and the length of its value. Returns -ENOENT when
 * the area has no such TLV.
 */
static int fpga_mgr_img_tlv_find(const struct flash_area *fa, uint32_t off, uint16_t magic,
				 uint16_t type, uint32_t *val_off, uint16_t *val_len)
{
	struct image_tlv_info info;
	struct image_tlv tlv;
	uint32_t end;
	int err;

	if (sizeof(info) > (fa->fa_size - off)) {
		return -EBADMSG;
	}

	err = flash_area_read(fa, off, &info, sizeof(info));
	if (err != 0) {
		return err;
	}

	/* The size of the TLV area includes its info header */
	if ((sys_le16_to_cpu(info.it_magic) != magic) ||
	    (sys_le16_to_cpu(info.it_tlv_tot) < sizeof(info)) ||
	    (sys_le16_to_cpu(info.it_tlv_tot) > (fa->fa_size - off))) {
		LOG_ERR("No TLV area at offset %u: magic 0x%04x size %u", off,
			sys_le16_to_cpu(info.it_magic), sys_le16_to_cpu(info.it_tlv_tot));
		return -EBADMSG;
	}

	LOG_DBG("TLV area at offset %u, %u bytes", off, sys_le16_to_cpu(info.it_tlv_tot));

	end = off + sys_le16_to_cpu(info.it_tlv_tot);
	off += sizeof(info);

	while ((end - off) >= sizeof(tlv)) {
		uint16_t len;

		err = flash_area_read(fa, off, &tlv, sizeof(tlv));
		if (err != 0) {
			return err;
		}
		off += sizeof(tlv);
		len = sys_le16_to_cpu(tlv.it_len);

		LOG_DBG("TLV type 0x%04x, %u bytes", sys_le16_to_cpu(tlv.it_type), len);

		if (len > (end - off)) {
			return -EBADMSG;
		}

		if (sys_le16_to_cpu(tlv.it_type) != type) {
			off += len;
			continue;
		}

		*val_off = off;
		*val_len = len;

		return 0;
	}

	return -ENOENT;
}

/*
 * An FPGA image carries the bitstream TLV among its protected TLVs, which tells it from an
 * application image; the value of the TLV is not interpreted
 */
static int fpga_mgr_img_bitstream_tlv_check(const struct flash_area *fa, uint32_t off,
					    uint32_t prot_size)
{
	uint32_t val_off;
	uint16_t val_len;
	int err;

	if (prot_size == 0U) {
		LOG_DBG("No protected TLVs");
		return -ENOEXEC;
	}

	err = fpga_mgr_img_tlv_find(fa, off, IMAGE_TLV_PROT_INFO_MAGIC,
				    FPGA_MGR_IMG_TLV_BITSTREAM, &val_off, &val_len);
	if ((err == -ENOENT) || (err == -EBADMSG)) {
		LOG_DBG("No bitstream TLV");
		return -ENOEXEC;
	}

	return err;
}

/* Find the SHA-256 TLV in the unprotected TLV area and read its value */
static int fpga_mgr_img_sha256_tlv_read(const struct flash_area *fa,
					const struct fpga_mgr_img_layout *layout, uint8_t *hash)
{
	uint32_t off;
	uint16_t len;
	int err;

	err = fpga_mgr_img_tlv_find(fa, layout->hashed_size, IMAGE_TLV_INFO_MAGIC,
				    IMAGE_TLV_SHA256, &off, &len);
	if (err == -ENOENT) {
		LOG_ERR("No SHA-256 TLV");
		return -EBADMSG;
	}

	if (err != 0) {
		return err;
	}

	if (len != FPGA_MGR_IMG_HASH_SIZE) {
		return -EBADMSG;
	}

	return flash_area_read(fa, off, hash, FPGA_MGR_IMG_HASH_SIZE);
}

static int fpga_mgr_img_header_read(const struct flash_area *fa, struct fpga_mgr_img_layout *layout)
{
	struct image_header hdr;
	uint32_t prot_size;
	int err;

	err = flash_area_read(fa, 0, &hdr, sizeof(hdr));
	if (err != 0) {
		LOG_ERR("Header read failed: %d", err);
		return err;
	}

	/* All header fields are little-endian */
	layout->ver = hdr.ih_ver;
	layout->ver.iv_revision = sys_le16_to_cpu(hdr.ih_ver.iv_revision);
	layout->ver.iv_build_num = sys_le32_to_cpu(hdr.ih_ver.iv_build_num);
	layout->hdr_size = sys_le16_to_cpu(hdr.ih_hdr_size);
	layout->img_size = sys_le32_to_cpu(hdr.ih_img_size);
	prot_size = sys_le16_to_cpu(hdr.ih_protect_tlv_size);

	LOG_DBG("Header: magic 0x%08x hdr %u img %u prot TLVs %u flags 0x%08x, area %zu bytes",
		sys_le32_to_cpu(hdr.ih_magic), layout->hdr_size, layout->img_size, prot_size,
		sys_le32_to_cpu(hdr.ih_flags), (size_t)fa->fa_size);

	if ((sys_le32_to_cpu(hdr.ih_magic) != IMAGE_MAGIC) || (layout->hdr_size < sizeof(hdr)) ||
	    (layout->img_size == 0U) || (layout->hdr_size > fa->fa_size) ||
	    (layout->img_size > (fa->fa_size - layout->hdr_size)) ||
	    (prot_size > (fa->fa_size - layout->hdr_size - layout->img_size))) {
		LOG_DBG("Bad magic or sizes");
		return -ENOEXEC;
	}

	/* The payload would not be a bitstream */
	if ((sys_le32_to_cpu(hdr.ih_flags) & (ENCRYPTIONFLAGS | COMPRESSIONFLAGS)) != 0U) {
		LOG_ERR("Encrypted or compressed image");
		return -ENOEXEC;
	}

	layout->hashed_size = layout->hdr_size + layout->img_size + prot_size;

	return fpga_mgr_img_bitstream_tlv_check(fa, layout->hdr_size + layout->img_size, prot_size);
}

#if defined(CONFIG_FPGA_MGR_LOADER_IMG_VERIFY_SHA256)
/* Compare the SHA-256 of the hashed range of the image with its SHA-256 TLV */
static int fpga_mgr_img_sha256_verify(const struct flash_area *fa,
				      const struct fpga_mgr_img_layout *layout)
{
	/* Flash read buffer the image is hashed through */
	static uint8_t read_buf[CONFIG_FPGA_MGR_LOADER_IMG_HASH_BUF_SIZE];
	/* Serializes the use of the read buffer by loads and image descriptions */
	static K_MUTEX_DEFINE(hash_lock);
	uint8_t expected[FPGA_MGR_IMG_HASH_SIZE];
	const struct flash_area_check check = {
		.match = expected,
		.clen = layout->hashed_size,
		.off = 0U,
		.rbuf = read_buf,
		.rblen = sizeof(read_buf),
	};
	int err;

	err = fpga_mgr_img_sha256_tlv_read(fa, layout, expected);
	if (err != 0) {
		return err;
	}

	(void)k_mutex_lock(&hash_lock, K_FOREVER);
	err = flash_area_check_int_sha256(fa, &check);
	k_mutex_unlock(&hash_lock);

	return err;
}
#endif /* CONFIG_FPGA_MGR_LOADER_IMG_VERIFY_SHA256 */

static int fpga_mgr_img_check(const struct flash_area *fa, struct fpga_mgr_img_layout *layout)
{
	int err;

	err = fpga_mgr_img_header_read(fa, layout);
	if (err != 0) {
		return err;
	}

#if defined(CONFIG_FPGA_MGR_LOADER_IMG_VERIFY_SHA256)
	err = fpga_mgr_img_sha256_verify(fa, layout);
	if (err != 0) {
		return err;
	}
#endif

	return 0;
}

/* Accept only the major version of CONFIG_FPGA_MGR_LOADER_IMG_VERSION_MAJOR, unless it is -1 */
static int fpga_mgr_img_version_check(uint8_t major)
{
	if ((CONFIG_FPGA_MGR_LOADER_IMG_VERSION_MAJOR < 0) ||
	    (major == CONFIG_FPGA_MGR_LOADER_IMG_VERSION_MAJOR)) {
		return 0;
	}

	LOG_ERR("FPGA image of major version %u, %d expected", major,
		CONFIG_FPGA_MGR_LOADER_IMG_VERSION_MAJOR);

	return -EPROTONOSUPPORT;
}

int fpga_mgr_img_open(struct fpga_mgr_loader *ldr, size_t *size)
{
	struct fpga_mgr_img_loader *img = CONTAINER_OF(ldr, struct fpga_mgr_img_loader, loader);
	struct fpga_mgr_img_layout layout;
	int err;

	err = flash_area_open(img->area_id, &img->fa);
	if (err != 0) {
		LOG_ERR("Flash area %u: open failed (%d)", img->area_id, err);
		return err;
	}

	err = fpga_mgr_img_check(img->fa, &layout);
	if (err != 0) {
		LOG_ERR("Flash area %u: invalid FPGA image (%d)", img->area_id, err);
		flash_area_close(img->fa);
		return err;
	}

	err = fpga_mgr_img_version_check(layout.ver.iv_major);
	if (err != 0) {
		flash_area_close(img->fa);
		return err;
	}

	LOG_DBG("Flash area %u: bitstream at offset %u", img->area_id, layout.hdr_size);

	img->off = layout.hdr_size;
	*size = layout.img_size;

	return 0;
}

int fpga_mgr_img_read(struct fpga_mgr_loader *ldr, void *buf, size_t len)
{
	struct fpga_mgr_img_loader *img = CONTAINER_OF(ldr, struct fpga_mgr_img_loader, loader);
	int err;

	err = flash_area_read(img->fa, img->off, buf, len);
	img->off += len;

	return err;
}

void fpga_mgr_img_close(struct fpga_mgr_loader *ldr)
{
	struct fpga_mgr_img_loader *img = CONTAINER_OF(ldr, struct fpga_mgr_img_loader, loader);

	flash_area_close(img->fa);
}

int fpga_mgr_img_info(uint8_t area_id, bool verify, struct fpga_mgr_img_info *info)
{
	const struct flash_area *fa;
	struct fpga_mgr_img_layout layout;
	int err;

	err = flash_area_open(area_id, &fa);
	if (err != 0) {
		return err;
	}

	err = fpga_mgr_img_header_read(fa, &layout);
	if (err == 0) {
		err = fpga_mgr_img_sha256_tlv_read(fa, &layout, info->hash);
	}

#if defined(CONFIG_FPGA_MGR_LOADER_IMG_VERIFY_SHA256)
	if ((err == 0) && verify) {
		err = fpga_mgr_img_sha256_verify(fa, &layout);
	}
#else
	ARG_UNUSED(verify);
#endif

	flash_area_close(fa);

	if (err == 0) {
		info->ver_major = layout.ver.iv_major;
		info->ver_minor = layout.ver.iv_minor;
		info->ver_revision = layout.ver.iv_revision;
		info->ver_build = layout.ver.iv_build_num;
		info->size = layout.img_size;
	}

	return err;
}

int fpga_mgr_img_slot_area_id(uint32_t slot)
{
	static const int16_t slot_area_ids[FPGA_MGR_IMG_SLOT_COUNT] = {
		FPGA_MGR_IMG_SLOT_AREA_ID(0),
		FPGA_MGR_IMG_SLOT_AREA_ID(1),
		FPGA_MGR_IMG_SLOT_AREA_ID(2),
		FPGA_MGR_IMG_SLOT_AREA_ID(3),
	};

	if (slot >= ARRAY_SIZE(slot_area_ids)) {
		return -ENOENT;
	}

	return slot_area_ids[slot];
}

#if defined(CONFIG_FPGA_MGR_LOADER_IMG_BOOT_SLOT)
/* Read the stored FPGA slot; a slot the board does not have counts as not stored */
static int fpga_mgr_img_boot_slot_load(void)
{
	uint8_t val;
	ssize_t len;
	int err;

	err = settings_subsys_init();
	if (err != 0) {
		return err;
	}

	len = settings_load_one(FPGA_MGR_IMG_BOOT_SLOT_KEY, &val, sizeof(val));
	if (len < 0) {
		return (int)len;
	}

	if (len != sizeof(val)) {
		return -ENOENT;
	}

	return fpga_mgr_img_slot_area_id(val);
}

int fpga_mgr_img_boot_slot_set(uint32_t slot)
{
	struct fpga_mgr_img_info info;
	uint8_t val = (uint8_t)slot;
	int area_id = fpga_mgr_img_slot_area_id(slot);
	int err;

	if (area_id < 0) {
		return area_id;
	}

	err = fpga_mgr_img_info((uint8_t)area_id, true, &info);
	if (err != 0) {
		return err;
	}

	err = fpga_mgr_img_version_check(info.ver_major);
	if (err != 0) {
		return err;
	}

	err = settings_subsys_init();
	if (err != 0) {
		return err;
	}

	return settings_save_one(FPGA_MGR_IMG_BOOT_SLOT_KEY, &val, sizeof(val));
}

int fpga_mgr_img_boot_slot_area_id(void)
{
	int area_id = fpga_mgr_img_boot_slot_load();

	if (area_id < 0) {
		LOG_DBG("No boot slot stored (%d)", area_id);
		return FPGA_MGR_IMG_BOOT_PARTITION_AREA_ID;
	}

	return area_id;
}
#else
int fpga_mgr_img_boot_slot_set(uint32_t slot)
{
	ARG_UNUSED(slot);

	return -ENOTSUP;
}

int fpga_mgr_img_boot_slot_area_id(void)
{
	return FPGA_MGR_IMG_BOOT_PARTITION_AREA_ID;
}
#endif /* CONFIG_FPGA_MGR_LOADER_IMG_BOOT_SLOT */
