/*
 * Copyright (c) 2026, Altera Corporation.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/drivers/fpga.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/mgmt/fpga_mgr/img_loader.h>
#include <zephyr/mgmt/mcumgr/grp/fpga_mgmt/fpga_mgmt.h>
#include <zephyr/mgmt/mcumgr/mgmt/handlers.h>
#include <zephyr/mgmt/mcumgr/mgmt/mgmt.h>
#include <zephyr/mgmt/mcumgr/smp/smp.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/storage/stream_flash.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <zcbor_common.h>
#include <zcbor_decode.h>
#include <zcbor_encode.h>

#include <mgmt/mcumgr/util/zcbor_bulk.h>

#include <bootutil/image.h>

LOG_MODULE_REGISTER(mcumgr_fpga_grp, CONFIG_MCUMGR_GRP_FPGA_LOG_LEVEL);

/* Longest version string: "255.255.65535.4294967295" */
#define FPGA_MGMT_VERSION_STR_MAX 25

/* State of the upload; slot, off and size are valid while it is in progress */
static struct {
	struct stream_flash_ctx stream;
	uint8_t buf[CONFIG_MCUMGR_GRP_FPGA_WRITE_BUF_SIZE];
	bool active;
	uint32_t slot;
	size_t off;
	size_t size;
} upload;

/* Serializes the commands: the upload state and the flash of the slots */
static K_MUTEX_DEFINE(grp_lock);

/* Group error code for a negative errno code from fpga_mgr */
static uint16_t fpga_mgmt_image_err(int err)
{
	switch (err) {
	case -ENOEXEC:
	case -EBADMSG:
		return FPGA_MGMT_GRP_ERR_INVALID_IMAGE;
	case -EILSEQ:
		return FPGA_MGMT_GRP_ERR_INVALID_HASH;
	case -EPROTONOSUPPORT:
		return FPGA_MGMT_GRP_ERR_INCOMPATIBLE_IMAGE;
	case -ENODEV:
		return FPGA_MGMT_GRP_ERR_FPGA_NOT_READY;
	default:
		return FPGA_MGMT_GRP_ERR_UNKNOWN;
	}
}

/* Whether the board has an FPGA slot other than this one */
static bool fpga_mgmt_slot_has_other(uint32_t slot)
{
	for (uint32_t other = 0U; other < FPGA_MGR_IMG_SLOT_COUNT; other++) {
		if ((other != slot) && (fpga_mgr_img_slot_area_id(other) >= 0)) {
			return true;
		}
	}

	return false;
}

/*
 * The image loaded at boot is kept as long as the boot slot can be moved to another slot:
 * the client uploads to that slot and selects it first. A boot slot without an image, and
 * the boot slot of a board that cannot select another one, can be written.
 */
static bool fpga_mgmt_slot_protected(uint32_t slot)
{
	struct fpga_mgr_img_info info;
	int area_id = fpga_mgr_img_slot_area_id(slot);

	if (!IS_ENABLED(CONFIG_FPGA_MGR_LOADER_IMG_BOOT_SLOT) || !fpga_mgmt_slot_has_other(slot)) {
		return false;
	}

	if (area_id != fpga_mgr_img_boot_slot_area_id()) {
		return false;
	}

	/* The hash is not computed here: the header says whether the slot holds an image */
	return fpga_mgr_img_info((uint8_t)area_id, false, &info) == 0;
}

/* Decode {"slot": uint} and check it names an FPGA slot that is not being uploaded to */
static int fpga_mgmt_slot_request(struct smp_streamer *ctxt, uint32_t *slot, uint16_t *rc)
{
	zcbor_state_t *zsd = ctxt->reader->zs;
	size_t decoded;

	struct zcbor_map_decode_key_val slot_decode[] = {
		ZCBOR_MAP_DECODE_KEY_DECODER("slot", zcbor_uint32_decode, slot),
	};

	*slot = 0U;

	if (zcbor_map_decode_bulk(zsd, slot_decode, ARRAY_SIZE(slot_decode), &decoded) != 0) {
		return MGMT_ERR_EINVAL;
	}

	if (fpga_mgr_img_slot_area_id(*slot) < 0) {
		*rc = FPGA_MGMT_GRP_ERR_INVALID_SLOT;
	} else if (upload.active && (upload.slot == *slot)) {
		*rc = FPGA_MGMT_GRP_ERR_BUSY;
	} else {
		*rc = FPGA_MGMT_GRP_ERR_OK;
	}

	return MGMT_ERR_EOK;
}

/* Handle a {"slot": uint} request by running the action on the slot it names */
static int fpga_mgmt_slot_command(struct smp_streamer *ctxt, uint16_t (*action)(uint32_t slot))
{
	zcbor_state_t *zse = ctxt->writer->zs;
	uint32_t slot;
	uint16_t rc = FPGA_MGMT_GRP_ERR_OK;
	int ret;

	(void)k_mutex_lock(&grp_lock, K_FOREVER);

	ret = fpga_mgmt_slot_request(ctxt, &slot, &rc);
	if ((ret == MGMT_ERR_EOK) && (rc == FPGA_MGMT_GRP_ERR_OK)) {
		rc = action(slot);
	}

	k_mutex_unlock(&grp_lock);

	if (ret != MGMT_ERR_EOK) {
		return ret;
	}

	if ((rc != FPGA_MGMT_GRP_ERR_OK) && !smp_add_cmd_err(zse, ZEPHYR_MGMT_GRP_FPGA, rc)) {
		return MGMT_ERR_EMSGSIZE;
	}

	return MGMT_ERR_EOK;
}

static uint16_t fpga_mgmt_upload_start(uint32_t slot, size_t size, const struct zcbor_string *data)
{
	const struct flash_area *fa;
	int area_id = fpga_mgr_img_slot_area_id(slot);
	uint16_t rc = FPGA_MGMT_GRP_ERR_OK;
	int err;

	if (area_id < 0) {
		return FPGA_MGMT_GRP_ERR_INVALID_SLOT;
	}

	/*
	 * The image header comes first, with the magic as its first field; the rest is
	 * checked when the upload is complete
	 */
	if ((data->len < sizeof(struct image_header)) ||
	    (sys_get_le32(data->value) != IMAGE_MAGIC)) {
		return FPGA_MGMT_GRP_ERR_INVALID_IMAGE;
	}

	if (fpga_mgmt_slot_protected(slot)) {
		return FPGA_MGMT_GRP_ERR_BOOT_SLOT_PROTECTED;
	}

	if (flash_area_open((uint8_t)area_id, &fa) != 0) {
		return FPGA_MGMT_GRP_ERR_FLASH_OPEN_FAILED;
	}

	if ((size == 0U) || (size > fa->fa_size)) {
		rc = FPGA_MGMT_GRP_ERR_INVALID_LENGTH;
		goto close;
	}

	/* The request is valid: it replaces the upload in progress */
	upload.active = false;

	err = stream_flash_init(&upload.stream, flash_area_get_device(fa), upload.buf,
				sizeof(upload.buf), fa->fa_off, fa->fa_size, NULL);
	if (err != 0) {
		LOG_ERR("FPGA slot %u: stream init failed (%d)", slot, err);
		rc = FPGA_MGMT_GRP_ERR_FLASH_OPEN_FAILED;
		goto close;
	}

	LOG_INF("FPGA slot %u: upload of %zu bytes started", slot, size);
	upload.active = true;
	upload.slot = slot;
	upload.off = 0U;
	upload.size = size;

close:
	flash_area_close(fa);

	return rc;
}

/* Check the image once all of it is written; a bad image is reported to the client */
static uint16_t fpga_mgmt_upload_finish(void)
{
	struct fpga_mgr_img_info info;
	uint32_t slot = upload.slot;
	int err;

	upload.active = false;

	err = fpga_mgr_img_info((uint8_t)fpga_mgr_img_slot_area_id(slot), true, &info);
	if (err != 0) {
		LOG_ERR("FPGA slot %u: invalid image after upload (%d)", slot, err);
		return fpga_mgmt_image_err(err);
	}

	LOG_INF("FPGA slot %u: %u.%u.%u+%u, %u bytes of bitstream", slot, info.ver_major,
		info.ver_minor, info.ver_revision, info.ver_build, info.size);

	return FPGA_MGMT_GRP_ERR_OK;
}

/*
 * Request: {"slot": uint, "off": uint, "len": uint (first chunk), "data": bstr}
 * Response: {"off": uint}, the offset the client sends next
 */
static int fpga_mgmt_upload(struct smp_streamer *ctxt)
{
	zcbor_state_t *zse = ctxt->writer->zs;
	zcbor_state_t *zsd = ctxt->reader->zs;
	struct zcbor_string data = {0};
	uint32_t slot = 0U;
	size_t size = 0U;
	size_t off = SIZE_MAX;
	size_t decoded;
	size_t next_off = 0U;
	uint16_t rc = FPGA_MGMT_GRP_ERR_OK;
	bool last;
	bool ok;
	int err;

	struct zcbor_map_decode_key_val upload_decode[] = {
		ZCBOR_MAP_DECODE_KEY_DECODER("slot", zcbor_uint32_decode, &slot),
		ZCBOR_MAP_DECODE_KEY_DECODER("off", zcbor_size_decode, &off),
		ZCBOR_MAP_DECODE_KEY_DECODER("len", zcbor_size_decode, &size),
		ZCBOR_MAP_DECODE_KEY_DECODER("data", zcbor_bstr_decode, &data),
	};

	ok = zcbor_map_decode_bulk(zsd, upload_decode, ARRAY_SIZE(upload_decode), &decoded) == 0;
	if (!ok || (off == SIZE_MAX) ||
	    !zcbor_map_decode_bulk_key_found(upload_decode, ARRAY_SIZE(upload_decode), "data")) {
		return MGMT_ERR_EINVAL;
	}

	(void)k_mutex_lock(&grp_lock, K_FOREVER);

	/* Offset 0 starts a new upload, which replaces the one in progress */
	if (off == 0U) {
		rc = fpga_mgmt_upload_start(slot, size, &data);
	}

	if (rc != FPGA_MGMT_GRP_ERR_OK) {
		goto respond;
	}

	/* No upload to this slot in progress: tell the client to start from 0 */
	if (!upload.active || (upload.slot != slot)) {
		next_off = 0U;
		goto respond;
	}

	/* Not the expected chunk: tell the client where to resume */
	if (off != upload.off) {
		next_off = upload.off;
		goto respond;
	}

	if (data.len > (upload.size - upload.off)) {
		upload.active = false;
		rc = FPGA_MGMT_GRP_ERR_INVALID_LENGTH;
		goto respond;
	}

	last = (upload.off + data.len) == upload.size;

	err = stream_flash_buffered_write(&upload.stream, data.value, data.len, last);
	if (err != 0) {
		LOG_ERR("FPGA slot %u: write at offset %zu failed (%d)", upload.slot, upload.off,
			err);
		upload.active = false;
		rc = FPGA_MGMT_GRP_ERR_FLASH_WRITE_FAILED;
		goto respond;
	}

	upload.off += data.len;
	next_off = upload.off;

	if (last) {
		rc = fpga_mgmt_upload_finish();
	}

respond:
	if (rc != FPGA_MGMT_GRP_ERR_OK) {
		ok = smp_add_cmd_err(zse, ZEPHYR_MGMT_GRP_FPGA, rc);
	} else {
		ok = zcbor_tstr_put_lit(zse, "off") && zcbor_size_put(zse, next_off);
	}

	k_mutex_unlock(&grp_lock);

	return ok ? MGMT_ERR_EOK : MGMT_ERR_EMSGSIZE;
}

static bool fpga_mgmt_slot_encode(zcbor_state_t *zse, uint32_t slot, int area_id, bool boot)
{
	struct fpga_mgr_img_info info;
	char version[FPGA_MGMT_VERSION_STR_MAX];
	bool ok;

	ok = zcbor_map_start_encode(zse, 5) && zcbor_tstr_put_lit(zse, "slot") &&
	     zcbor_uint32_put(zse, slot) && zcbor_tstr_put_lit(zse, "boot") &&
	     zcbor_bool_put(zse, boot);

	/* The hash is not computed here: listing must not take seconds per slot */
	if (ok && (fpga_mgr_img_info((uint8_t)area_id, false, &info) == 0)) {
		(void)snprintf(version, sizeof(version), "%u.%u.%u.%u", info.ver_major,
			       info.ver_minor, info.ver_revision, info.ver_build);

		ok = zcbor_tstr_put_lit(zse, "version") &&
		     zcbor_tstr_put_term(zse, version, sizeof(version)) &&
		     zcbor_tstr_put_lit(zse, "len") && zcbor_uint32_put(zse, info.size) &&
		     zcbor_tstr_put_lit(zse, "hash") &&
		     zcbor_bstr_encode_ptr(zse, info.hash, sizeof(info.hash));
	}

	return ok && zcbor_map_end_encode(zse, 5);
}

/*
 * Response: {"slots": [{"slot": uint, "boot": bool, "version": tstr, "len": uint,
 *                       "hash": bstr}, ...]}
 * "version", "len" and "hash" are present only for a slot that holds a valid image.
 */
static int fpga_mgmt_list(struct smp_streamer *ctxt)
{
	zcbor_state_t *zse = ctxt->writer->zs;
	int boot_area_id;
	bool ok;

	(void)k_mutex_lock(&grp_lock, K_FOREVER);

	boot_area_id = fpga_mgr_img_boot_slot_area_id();

	ok = zcbor_tstr_put_lit(zse, "slots") &&
	     zcbor_list_start_encode(zse, FPGA_MGR_IMG_SLOT_COUNT);

	for (uint32_t slot = 0U; ok && (slot < FPGA_MGR_IMG_SLOT_COUNT); slot++) {
		int area_id = fpga_mgr_img_slot_area_id(slot);

		if (area_id < 0) {
			continue;
		}

		ok = fpga_mgmt_slot_encode(zse, slot, area_id, area_id == boot_area_id);
	}

	ok = ok && zcbor_list_end_encode(zse, FPGA_MGR_IMG_SLOT_COUNT);

	k_mutex_unlock(&grp_lock);

	return ok ? MGMT_ERR_EOK : MGMT_ERR_EMSGSIZE;
}

/* Erase the first erase page of the slot, which holds the image header */
static int fpga_mgmt_slot_erase_header(const struct flash_area *fa)
{
	struct flash_pages_info page;
	int err;

	err = flash_get_page_info_by_offs(flash_area_get_device(fa), fa->fa_off, &page);
	if (err != 0) {
		return err;
	}

	return flash_area_flatten(fa, 0, MIN(page.size, fa->fa_size));
}

/* Whether the slot holds nothing but the erased value of its flash */
static int fpga_mgmt_slot_check_empty(const struct flash_area *fa, bool *empty)
{
	uint8_t buf[64];
	uint8_t erased[sizeof(buf)];
	size_t len;
	int err;

	*empty = false;
	memset(erased, flash_area_erased_val(fa), sizeof(erased));

	for (size_t off = 0U; off < fa->fa_size; off += len) {
		len = MIN(sizeof(buf), fa->fa_size - off);

		err = flash_area_read(fa, (off_t)off, buf, len);
		if (err != 0) {
			return err;
		}

		if (memcmp(buf, erased, len) != 0) {
			return 0;
		}
	}

	*empty = true;

	return 0;
}

/* Erase the whole slot, unless it is erased already */
static int fpga_mgmt_slot_erase_all(const struct flash_area *fa)
{
	bool empty;
	int err;

	err = fpga_mgmt_slot_check_empty(fa, &empty);
	if ((err != 0) || empty) {
		return err;
	}

	return flash_area_flatten(fa, 0, fa->fa_size);
}

static uint16_t fpga_mgmt_slot_erase(uint32_t slot)
{
	const struct flash_area *fa;
	int err;

	if (fpga_mgmt_slot_protected(slot)) {
		return FPGA_MGMT_GRP_ERR_BOOT_SLOT_PROTECTED;
	}

	if (flash_area_open((uint8_t)fpga_mgr_img_slot_area_id(slot), &fa) != 0) {
		return FPGA_MGMT_GRP_ERR_FLASH_OPEN_FAILED;
	}

	err = IS_ENABLED(CONFIG_MCUMGR_GRP_FPGA_ERASE_HEADER_ONLY) ? fpga_mgmt_slot_erase_header(fa)
								   : fpga_mgmt_slot_erase_all(fa);

	flash_area_close(fa);

	if (err != 0) {
		LOG_ERR("FPGA slot %u: erase failed (%d)", slot, err);
		return FPGA_MGMT_GRP_ERR_FLASH_ERASE_FAILED;
	}

	return FPGA_MGMT_GRP_ERR_OK;
}

/*
 * Request: {"slot": uint}
 * Response: {} on success
 */
static int fpga_mgmt_erase(struct smp_streamer *ctxt)
{
	return fpga_mgmt_slot_command(ctxt, fpga_mgmt_slot_erase);
}

/* Load the image in the slot into the FPGA; fpga_mgr checks it first */
static uint16_t fpga_mgmt_slot_load(uint32_t slot)
{
	struct fpga_mgr_img_loader img =
		FPGA_MGR_IMG_LOADER((uint8_t)fpga_mgr_img_slot_area_id(slot));
	uint16_t rc;
	int err;

	err = fpga_mgr_load(&img.loader);
	if (err == 0) {
		return FPGA_MGMT_GRP_ERR_OK;
	}

	LOG_ERR("FPGA slot %u: load failed (%d)", slot, err);

	rc = fpga_mgmt_image_err(err);

	return (rc == FPGA_MGMT_GRP_ERR_UNKNOWN) ? FPGA_MGMT_GRP_ERR_LOAD_FAILED : rc;
}

/*
 * Request: {"slot": uint}
 * Response: {} once the FPGA is configured
 */
static int fpga_mgmt_load(struct smp_streamer *ctxt)
{
	return fpga_mgmt_slot_command(ctxt, fpga_mgmt_slot_load);
}

/*
 * Response: {"active": bool, "info": tstr}
 */
static int fpga_mgmt_status(struct smp_streamer *ctxt)
{
	/* fpga_mgr loads the images into the same device */
	const struct device *const fpga_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_fpga));
	zcbor_state_t *zse = ctxt->writer->zs;
	const char *info;
	bool ok;

	if (!device_is_ready(fpga_dev)) {
		ok = smp_add_cmd_err(zse, ZEPHYR_MGMT_GRP_FPGA, FPGA_MGMT_GRP_ERR_FPGA_NOT_READY);
		return ok ? MGMT_ERR_EOK : MGMT_ERR_EMSGSIZE;
	}

	info = fpga_get_info(fpga_dev);

	ok = zcbor_tstr_put_lit(zse, "active") &&
	     zcbor_bool_put(zse, fpga_get_status(fpga_dev) == FPGA_STATUS_ACTIVE) &&
	     zcbor_tstr_put_lit(zse, "info") &&
	     zcbor_tstr_put_term(zse, (info != NULL) ? info : "", CONFIG_ZCBOR_MAX_STR_LEN);

	return ok ? MGMT_ERR_EOK : MGMT_ERR_EMSGSIZE;
}

#if defined(CONFIG_FPGA_MGR_LOADER_IMG_BOOT_SLOT)
/* Store the slot as the one loaded at boot; fpga_mgr checks its image first */
static uint16_t fpga_mgmt_slot_boot_set(uint32_t slot)
{
	uint16_t rc;
	int err;

	err = fpga_mgr_img_boot_slot_set(slot);
	if (err == 0) {
		LOG_INF("FPGA slot %u: loaded at boot", slot);
		return FPGA_MGMT_GRP_ERR_OK;
	}

	LOG_ERR("FPGA slot %u: not stored as the boot slot (%d)", slot, err);

	rc = fpga_mgmt_image_err(err);

	return (rc == FPGA_MGMT_GRP_ERR_UNKNOWN) ? FPGA_MGMT_GRP_ERR_BOOT_SLOT_FAILED : rc;
}

/*
 * Request: {"slot": uint}
 * Response: {} once the slot is stored
 */
static int fpga_mgmt_boot(struct smp_streamer *ctxt)
{
	return fpga_mgmt_slot_command(ctxt, fpga_mgmt_slot_boot_set);
}
#endif /* CONFIG_FPGA_MGR_LOADER_IMG_BOOT_SLOT */

#ifdef CONFIG_MCUMGR_SMP_SUPPORT_ORIGINAL_PROTOCOL
/*
 * @brief	Translate FPGA mgmt group error code into MCUmgr error code
 *
 * @param err	#fpga_mgmt_grp_err_code_t error code
 *
 * @return	#mcumgr_err_t error code
 */
static int fpga_mgmt_translate_error_code(uint16_t err)
{
	switch (err) {
	case FPGA_MGMT_GRP_ERR_INVALID_SLOT:
	case FPGA_MGMT_GRP_ERR_INVALID_LENGTH:
	case FPGA_MGMT_GRP_ERR_INVALID_IMAGE:
	case FPGA_MGMT_GRP_ERR_INVALID_HASH:
		return MGMT_ERR_EINVAL;
	case FPGA_MGMT_GRP_ERR_FLASH_OPEN_FAILED:
		return MGMT_ERR_ENOENT;
	case FPGA_MGMT_GRP_ERR_BUSY:
	case FPGA_MGMT_GRP_ERR_FPGA_NOT_READY:
	case FPGA_MGMT_GRP_ERR_BOOT_SLOT_PROTECTED:
		return MGMT_ERR_EBADSTATE;
	default:
		return MGMT_ERR_EUNKNOWN;
	}
}
#endif

static const struct mgmt_handler fpga_mgmt_handlers[] = {
	[FPGA_MGMT_GRP_ID_UPLOAD] = {
		.mh_read = NULL,
		.mh_write = fpga_mgmt_upload,
	},
	[FPGA_MGMT_GRP_ID_LIST] = {
		.mh_read = fpga_mgmt_list,
		.mh_write = NULL,
	},
	[FPGA_MGMT_GRP_ID_ERASE] = {
		.mh_read = NULL,
		.mh_write = fpga_mgmt_erase,
	},
	[FPGA_MGMT_GRP_ID_LOAD] = {
		.mh_read = NULL,
		.mh_write = fpga_mgmt_load,
	},
	[FPGA_MGMT_GRP_ID_STATUS] = {
		.mh_read = fpga_mgmt_status,
		.mh_write = NULL,
	},
#if defined(CONFIG_FPGA_MGR_LOADER_IMG_BOOT_SLOT)
	[FPGA_MGMT_GRP_ID_BOOT] = {
		.mh_read = NULL,
		.mh_write = fpga_mgmt_boot,
	},
#endif
};

static struct mgmt_group fpga_mgmt_group = {
	.mg_handlers = fpga_mgmt_handlers,
	.mg_handlers_count = ARRAY_SIZE(fpga_mgmt_handlers),
	.mg_group_id = ZEPHYR_MGMT_GRP_FPGA,
#ifdef CONFIG_MCUMGR_SMP_SUPPORT_ORIGINAL_PROTOCOL
	.mg_translate_error = fpga_mgmt_translate_error_code,
#endif
#ifdef CONFIG_MCUMGR_GRP_ENUM_DETAILS_NAME
	.mg_group_name = "fpga mgmt",
#endif
};

static void fpga_mgmt_register_group(void)
{
	mgmt_register_group(&fpga_mgmt_group);
}

MCUMGR_HANDLER_DEFINE(fpga_mgmt, fpga_mgmt_register_group);
