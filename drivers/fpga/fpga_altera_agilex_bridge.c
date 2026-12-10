/*
 * Copyright (c) 2024, Intel Corporation.
 * Copyright (c) 2026, Altera Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT altr_socfpga_agilex_bridge

#include <errno.h>
#include <string.h>

#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/firmware/altera_sdm/altera_sdm.h>
#include <zephyr/drivers/fpga.h>
#include <zephyr/drivers/sip_svc/sip_svc_agilex_smc.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "fpga_altera_agilex_bridge.h"

LOG_MODULE_REGISTER(altera_fpga, CONFIG_FPGA_LOG_LEVEL);

BUILD_ASSERT(CONFIG_FPGA_INIT_PRIORITY > CONFIG_ALTERA_SOCFPGA_SDM_INIT_PRIORITY,
	     "The FPGA driver sends its commands through the SDM, which must come up first");

BUILD_ASSERT((CONFIG_FPGA_LOAD_BUFFER_ALIGNMENT % ALTERA_FPGA_SDM_DATA_ALIGN) == 0,
	     "The buffer alignment must be a multiple of the SDM data alignment");

#if defined(CONFIG_FPGA_LOAD_STREAM)
BUILD_ASSERT((CONFIG_ALTERA_FPGA_FIRST_BLOCK_SIZE % ALTERA_FPGA_SDM_DATA_ALIGN) == 0 &&
		     (CONFIG_FPGA_LOAD_STREAM_BLOCK_SIZE % ALTERA_FPGA_SDM_DATA_ALIGN) == 0,
	     "The first block and stream block sizes must be multiples of the SDM data alignment");

/*
 * The SDM takes the rest of a bitstream only if the first RECONFIG_DATA
 * command reaches into its core section, so the start of a stream is
 * collected here and sent as one command, whatever the stream block size is.
 */
static uint8_t altera_fpga_first_block[CONFIG_ALTERA_FPGA_FIRST_BLOCK_SIZE]
	__aligned(CONFIG_FPGA_LOAD_BUFFER_ALIGNMENT);
#endif /* CONFIG_FPGA_LOAD_STREAM */

/*
 * Send a mailbox command with len argument words and wait for its response,
 * which must hold resp_words words. Returns 0, the positive error code of the
 * response header, or a negative errno.
 */
static int altera_fpga_mailbox(const struct device *dev, uint32_t cmd, const uint32_t *args,
			       size_t len, uint32_t *resp, size_t resp_words, k_timeout_t timeout)
{
	const struct altera_fpga_config *config = dev->config;
	size_t resp_len = resp_words;
	int ret;

	ret = altera_sdm_send(config->sdm, ALTERA_SDM_CALL_MAILBOX, cmd, args, len, resp, &resp_len,
			      timeout);
	if (ret == 0 && resp_len < resp_words) {
		LOG_ERR("Command 0x%x got a short response: %zu words", cmd, resp_len);
		return -EIO;
	}

	return ret;
}

/* Call a SiP SVC function of TF-A with len argument registers, from a1 on */
static int altera_fpga_smc(const struct device *dev, uint32_t func_id, const uint32_t *args,
			   size_t len)
{
	const struct altera_fpga_config *config = dev->config;
	size_t resp_len = 0;
	int ret;

	ret = altera_sdm_send(config->sdm, ALTERA_SDM_CALL_SMC, func_id, args, len, NULL, &resp_len,
			      ALTERA_FPGA_CMD_TIMEOUT);
	if (ret > 0) {
		LOG_ERR("SiP SVC call 0x%x failed: status %d", func_id, ret);
		return -EIO;
	}

	return ret;
}

/* 0 when the design runs, -EINPROGRESS while configuring, -EIO when it failed */
static int altera_fpga_status_decode(const uint32_t *status)
{
	switch (status[ALTERA_FPGA_STATUS_STATE]) {
	case ALTERA_SDM_CFGSTAT_CONFIG:
	case ALTERA_SDM_CFGSTAT_VAB_PREAUTH:
		return -EINPROGRESS;
	case ALTERA_SDM_CFGSTAT_IDLE:
		break;
	default:
		return -EIO;
	}

	if ((status[ALTERA_FPGA_STATUS_PIN] & ALTERA_SDM_PIN_NSTATUS) == 0U) {
		return -EIO;
	}

	if ((status[ALTERA_FPGA_STATUS_SOFTFUNC] & ALTERA_SDM_SOFTFUNC_CONF_DONE) == 0U ||
	    (status[ALTERA_FPGA_STATUS_SOFTFUNC] & ALTERA_SDM_SOFTFUNC_INIT_DONE) == 0U) {
		return -EINPROGRESS;
	}

	return 0;
}

/* Read the status words with the given status command */
static int altera_fpga_status_read(const struct device *dev, uint32_t cmd, uint32_t *status)
{
	int ret;

	ret = altera_fpga_mailbox(dev, cmd, NULL, 0, status, ALTERA_FPGA_STATUS_WORDS,
				  ALTERA_FPGA_CMD_TIMEOUT);
	if (ret > 0) {
		LOG_ERR("Status command 0x%x failed: error 0x%x", cmd, ret);
		return -EIO;
	}

	return ret;
}

/* Read the configuration state with the given status command */
static int altera_fpga_state(const struct device *dev, uint32_t cmd)
{
	uint32_t status[ALTERA_FPGA_STATUS_WORDS];
	int ret;

	ret = altera_fpga_status_read(dev, cmd, status);
	if (ret != 0) {
		return ret;
	}

	ret = altera_fpga_status_decode(status);
	if (ret == -EIO) {
		LOG_ERR("Configuration error: state 0x%x, pins 0x%x, location 0x%x, details 0x%x",
			status[ALTERA_FPGA_STATUS_STATE], status[ALTERA_FPGA_STATUS_PIN],
			status[ALTERA_FPGA_STATUS_ERROR_LOCATION],
			status[ALTERA_FPGA_STATUS_ERROR_DETAILS]);
	}

	return ret;
}

/* TF-A switches the bridges, bit 1 of its first argument applies the mask */
static int altera_fpga_switch_bridges(const struct device *dev, bool enable)
{
	const uint32_t args[] = {0, (enable ? BIT(0) : 0U) | BIT(1), ALTERA_FPGA_BRIDGE_MASK};

	return altera_fpga_smc(dev, SMC_FUNC_ID_SET_HPS_BRIDGES, args, ARRAY_SIZE(args));
}

/*
 * The soft IP in the fabric is only reachable while the fabric is configured
 * and the bridges are enabled, so its deferred devices are initialized after
 * the bridges are enabled and deinitialized before they are disabled.
 */
static void altera_fpga_child_nodes(const struct device *dev, bool init)
{
	const struct altera_fpga_config *config = dev->config;
	const struct device *child;
	int ret;

	for (size_t i = 0; i < config->num_children; i++) {
		child = config->children[i];
		if (child == NULL) {
			continue;
		}

		if (init) {
			ret = device_init(child);
		} else {
			ret = device_is_ready(child) ? device_deinit(child) : 0;
		}

		if (ret != 0 && ret != -EALREADY) {
			LOG_ERR("FPGA soft-IP %s %s failed (%d)", child->name,
				init ? "init" : "deinit", ret);
		}
	}
}

static int altera_fpga_on(const struct device *dev)
{
	int ret;

	/* The bridges are only touched while the fabric is configured and running */
	if (altera_fpga_state(dev, ALTERA_SDM_CMD_CONFIG_STATUS) != 0) {
		LOG_WRN("FPGA not ready, bridges not enabled");
		return -EIO;
	}

	ret = altera_fpga_switch_bridges(dev, true);
	if (ret != 0) {
		LOG_ERR("Bridge enable failed (%d)", ret);
		return ret;
	}

	altera_fpga_child_nodes(dev, true);

	return 0;
}

/* Disable the bridges of a running design, after its soft IP is gone */
static int altera_fpga_isolate(const struct device *dev)
{
	int ret;

	altera_fpga_child_nodes(dev, false);

	ret = altera_fpga_switch_bridges(dev, false);
	if (ret != 0) {
		LOG_ERR("Bridge disable failed (%d)", ret);
	}

	return ret;
}

static int altera_fpga_off(const struct device *dev)
{
	if (altera_fpga_state(dev, ALTERA_SDM_CMD_CONFIG_STATUS) != 0) {
		LOG_WRN("FPGA not ready, bridges not disabled");
		return -EIO;
	}

	return altera_fpga_isolate(dev);
}

/* Isolate the fabric and start a full reconfiguration */
static int altera_fpga_reconfig_begin(const struct device *dev)
{
	struct altera_fpga_data *data = dev->data;
	const uint32_t start_args[] = {1U};
	uint32_t status[ALTERA_FPGA_STATUS_WORDS];
	uint32_t resp[ALTERA_FPGA_RECONFIG_WORDS];
	int ret;

	/*
	 * Disabling the bridges is a handshake with the fabric, which only
	 * answers while a design runs; an unconfigured fabric is isolated
	 * already. A running design that cannot be isolated is not replaced,
	 * nor is the fabric reconfigured while its state is unknown.
	 */
	ret = altera_fpga_status_read(dev, ALTERA_SDM_CMD_CONFIG_STATUS, status);
	if (ret != 0) {
		return ret;
	}

	if (altera_fpga_status_decode(status) == 0) {
		ret = altera_fpga_isolate(dev);
		if (ret != 0) {
			return ret;
		}
	}

	/* TF-A programs the SDM address remapper on this call, as U-Boot relies on */
	ret = altera_fpga_smc(dev, SMC_FUNC_ID_FPGA_CONFIG_START, start_args,
			      ARRAY_SIZE(start_args));
	if (ret != 0) {
		return ret;
	}

	/* The call above starts a reconfiguration of its own, which is dropped */
	ret = altera_fpga_mailbox(dev, ALTERA_SDM_CMD_CANCEL, NULL, 0, NULL, 0,
				  ALTERA_FPGA_CMD_TIMEOUT);
	if (ret < 0) {
		return ret;
	}

	if (ret != 0 && ret != ALTERA_SDM_RESP_NO_VALID_RESP && ret != ALTERA_SDM_RESP_ERROR) {
		LOG_ERR("CANCEL failed: error 0x%x", ret);
		return -EIO;
	}

	ret = altera_fpga_mailbox(dev, ALTERA_SDM_CMD_RECONFIG, NULL, 0, resp, ARRAY_SIZE(resp),
				  ALTERA_FPGA_CMD_TIMEOUT);
	if (ret < 0) {
		return ret;
	}

	if (ret != 0 || resp[ALTERA_FPGA_RECONFIG_COUNT] == 0U ||
	    resp[ALTERA_FPGA_RECONFIG_BLOCK] == 0U) {
		LOG_ERR("RECONFIG failed: error 0x%x", ret);
		return -EIO;
	}

	data->block_size_max = resp[ALTERA_FPGA_RECONFIG_BLOCK];

	return 0;
}

/*
 * Hand len bytes at phys to the SDM, which reads them from DRAM, in blocks of
 * at most the size it accepts. The SDM has consumed them on return.
 */
static int altera_fpga_send(const struct device *dev, uintptr_t phys, uint32_t len)
{
	struct altera_fpga_data *data = dev->data;
	uint32_t sdm_addr = (uint32_t)(phys - ALTERA_FPGA_SDM_DRAM_BASE);
	const uint32_t cmd = ALTERA_SDM_CMD_RECONFIG_DATA | ALTERA_SDM_INDIRECT;
	uint32_t args[] = {ALTERA_FPGA_RECONFIG_DATA_FORMAT, 0U, 0U};
	int ret;

	sys_cache_data_flush_range((void *)phys, len);

	for (uint32_t off = 0; off < len; off += args[2]) {
		args[1] = sdm_addr + off;
		args[2] = MIN(len - off, data->block_size_max);

		ret = altera_fpga_mailbox(dev, cmd, args, ARRAY_SIZE(args), NULL, 0,
					  ALTERA_FPGA_DATA_TIMEOUT);
		if (ret != 0) {
			LOG_ERR("RECONFIG_DATA failed at offset %u (%d)", off, ret);
			return (ret < 0) ? ret : -EIO;
		}
	}

	return 0;
}

/* Wait for the configuration and enable the bridges, or give the reconfiguration up */
static int altera_fpga_reconfig_end(const struct device *dev, int ret)
{
	if (ret != 0) {
		(void)altera_fpga_mailbox(dev, ALTERA_SDM_CMD_CANCEL, NULL, 0, NULL, 0,
					  ALTERA_FPGA_CMD_TIMEOUT);
		return ret;
	}

	ret = -EINPROGRESS;
	for (uint32_t i = 0; i < ALTERA_FPGA_RECONFIG_POLL_COUNT && ret == -EINPROGRESS; i++) {
		k_sleep(ALTERA_FPGA_RECONFIG_POLL_INTERVAL);
		ret = altera_fpga_state(dev, ALTERA_SDM_CMD_RECONFIG_STATUS);
	}

	if (ret == -EINPROGRESS) {
		LOG_ERR("Configuration did not complete");
		return -ETIMEDOUT;
	}

	if (ret != 0) {
		return ret;
	}

	return altera_fpga_on(dev);
}

/* The SDM reads the bitstream itself, from the first 4 GiB of DRAM */
static int altera_fpga_check_buffer(uintptr_t phys, uint32_t len)
{
	if (phys < ALTERA_FPGA_SDM_DRAM_BASE ||
	    (uint64_t)(phys - ALTERA_FPGA_SDM_DRAM_BASE) + len > BIT64(32)) {
		return -EFAULT;
	}

	if (!IS_ALIGNED(phys, ALTERA_FPGA_SDM_DATA_ALIGN)) {
		LOG_ERR("Bitstream buffer is not %u-byte aligned", ALTERA_FPGA_SDM_DATA_ALIGN);
		return -EINVAL;
	}

	return 0;
}

#if defined(CONFIG_FPGA_LOAD_STREAM)
static int altera_fpga_stream_end(const struct device *dev, int ret)
{
	struct altera_fpga_data *data = dev->data;

	ret = altera_fpga_reconfig_end(dev, ret);
	data->streaming = false;
	k_mutex_unlock(&data->load_lock);

	return ret;
}

static int altera_fpga_stream_begin(const struct device *dev)
{
	struct altera_fpga_data *data = dev->data;
	int ret;

	if (k_mutex_lock(&data->load_lock, K_NO_WAIT) != 0) {
		return -EBUSY;
	}

	ret = altera_fpga_reconfig_begin(dev);
	if (ret == 0 && MAX(CONFIG_FPGA_LOAD_STREAM_BLOCK_SIZE, sizeof(altera_fpga_first_block)) >
				data->block_size_max) {
		LOG_ERR("Stream or first block size exceeds the SDM block size %u",
			data->block_size_max);
		ret = -EINVAL;
	}

	if (ret != 0) {
		(void)altera_fpga_reconfig_end(dev, ret);
		k_mutex_unlock(&data->load_lock);
		return ret;
	}

	data->first_len = 0U;
	data->first_sent = false;
	data->streaming = true;

	return 0;
}

/* Collect the start of the stream; returns the number of bytes taken from buf */
static int altera_fpga_stream_first(const struct device *dev, const uint8_t *buf, uint32_t len,
				    bool last)
{
	struct altera_fpga_data *data = dev->data;
	uint32_t take = MIN(len, sizeof(altera_fpga_first_block) - data->first_len);
	int ret;

	/* The last call of a stream can come without data */
	if (take > 0U) {
		memcpy(&altera_fpga_first_block[data->first_len], buf, take);
		data->first_len += take;
	}

	if (data->first_len < sizeof(altera_fpga_first_block) && !last) {
		return (int)take;
	}

	if (data->first_len > 0U) {
		ret = altera_fpga_send(dev, (uintptr_t)altera_fpga_first_block, data->first_len);
		if (ret != 0) {
			return ret;
		}
	}

	data->first_sent = true;

	return (int)take;
}

/* One block of a stream: a full block continues it, a shorter one ends it */
static int altera_fpga_stream_block(const struct device *dev, const uint8_t *buf, uint32_t len)
{
	struct altera_fpga_data *data = dev->data;
	bool last = len < CONFIG_FPGA_LOAD_STREAM_BLOCK_SIZE;
	int ret;

	if (!data->streaming) {
		ret = altera_fpga_stream_begin(dev);
		if (ret != 0) {
			return ret;
		}
	}

	if (!data->first_sent) {
		ret = altera_fpga_stream_first(dev, buf, len, last);
		if (ret < 0) {
			return altera_fpga_stream_end(dev, ret);
		}

		buf += ret;
		len -= (uint32_t)ret;
	}

	if (len > 0U) {
		ret = altera_fpga_check_buffer((uintptr_t)buf, len);
		if (ret == 0) {
			ret = altera_fpga_send(dev, (uintptr_t)buf, len);
		}

		if (ret != 0) {
			return altera_fpga_stream_end(dev, ret);
		}
	}

	return last ? altera_fpga_stream_end(dev, 0) : 0;
}

/* One fpga_load() call of a stream */
static int altera_fpga_load_stream(const struct device *dev, const uint8_t *buf, uint32_t len)
{
	struct altera_fpga_data *data = dev->data;
	int ret;

	if (buf == NULL && len != 0U) {
		return -EFAULT;
	}

	/*
	 * The thread that started a stream holds the lock until the stream
	 * ends, so only that thread gets it again here and continues the
	 * stream; the stream state is read with the lock held.
	 */
	if (k_mutex_lock(&data->load_lock, K_NO_WAIT) != 0) {
		return -EBUSY;
	}

	ret = altera_fpga_stream_block(dev, buf, len);
	k_mutex_unlock(&data->load_lock);

	return ret;
}
#endif /* CONFIG_FPGA_LOAD_STREAM */

/*
 * Full reconfiguration: bridges off, bitstream, bridges on. The SDM reads the
 * bitstream from the buffer of the caller, which is written back from the
 * cache first.
 */
static int altera_fpga_load(const struct device *dev, uint32_t *image_ptr, uint32_t img_size)
{
	struct altera_fpga_data *data = dev->data;
	uintptr_t phys = (uintptr_t)image_ptr;
	int ret;

#if defined(CONFIG_FPGA_LOAD_STREAM)
	if (data->streaming || img_size == CONFIG_FPGA_LOAD_STREAM_BLOCK_SIZE) {
		return altera_fpga_load_stream(dev, (const uint8_t *)image_ptr, img_size);
	}
#endif

	if (image_ptr == NULL) {
		return -EFAULT;
	}

	if (img_size == 0U) {
		return -ENOSR;
	}

	ret = altera_fpga_check_buffer(phys, img_size);
	if (ret != 0) {
		return ret;
	}

	if (k_mutex_lock(&data->load_lock, K_NO_WAIT) != 0) {
		return -EBUSY;
	}

	ret = altera_fpga_reconfig_begin(dev);
	if (ret == 0) {
		ret = altera_fpga_send(dev, phys, img_size);
	}

	ret = altera_fpga_reconfig_end(dev, ret);
	k_mutex_unlock(&data->load_lock);

	return ret;
}

static enum FPGA_status altera_fpga_get_status(const struct device *dev)
{
	if (altera_fpga_state(dev, ALTERA_SDM_CMD_CONFIG_STATUS) != 0) {
		return FPGA_STATUS_INACTIVE;
	}

	return FPGA_STATUS_ACTIVE;
}

static const char *altera_fpga_get_info(const struct device *dev)
{
	ARG_UNUSED(dev);

	return "Intel SoCFPGA Agilex FPGA (full reconfig; bridges in load)";
}

static int altera_fpga_init(const struct device *dev)
{
	const struct altera_fpga_config *config = dev->config;
	struct altera_fpga_data *data = dev->data;

	if (!device_is_ready(config->sdm)) {
		LOG_ERR("SDM device not ready");
		return -ENODEV;
	}

	k_mutex_init(&data->load_lock);

	return 0;
}

static DEVICE_API(fpga, altera_fpga_api) = {
	.on = altera_fpga_on,
	.off = altera_fpga_off,
	.get_status = altera_fpga_get_status,
	.get_info = altera_fpga_get_info,
	.load = altera_fpga_load,
};

#define ALTERA_FPGA_CHILD(node_id)                                                                 \
	IF_ENABLED(DT_NODE_HAS_PROP(node_id, compatible), (DEVICE_DT_GET(node_id),))

#define ALTERA_FPGA_DEVICE_DEFINE(inst)                                                            \
	static const struct device *const altera_fpga_children_##inst[] = {                        \
		DT_INST_FOREACH_CHILD_STATUS_OKAY(inst, ALTERA_FPGA_CHILD) NULL,                   \
	};                                                                                         \
	static const struct altera_fpga_config altera_fpga_config_##inst = {                       \
		.sdm = DEVICE_DT_GET(DT_INST_PHANDLE(inst, firmware)),                             \
		.children = altera_fpga_children_##inst,                                           \
		.num_children = ARRAY_SIZE(altera_fpga_children_##inst),                           \
	};                                                                                         \
	static struct altera_fpga_data altera_fpga_data_##inst;                                    \
	DEVICE_DT_INST_DEFINE(inst, altera_fpga_init, NULL, &altera_fpga_data_##inst,              \
			      &altera_fpga_config_##inst, POST_KERNEL, CONFIG_FPGA_INIT_PRIORITY,  \
			      &altera_fpga_api);

DT_INST_FOREACH_STATUS_OKAY(ALTERA_FPGA_DEVICE_DEFINE)
