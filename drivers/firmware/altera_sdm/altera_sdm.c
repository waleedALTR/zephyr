/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT altr_socfpga_sdm

#include <zephyr/device.h>
#include <zephyr/drivers/firmware/altera_sdm/altera_sdm.h>
#include <zephyr/drivers/sip_svc/sip_svc_agilex_mailbox.h>
#include <zephyr/drivers/sip_svc/sip_svc_agilex_smc.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sip_svc/sip_svc.h>
#include <zephyr/spinlock.h>

LOG_MODULE_REGISTER(altera_sdm, CONFIG_ALTERA_SOCFPGA_SDM_LOG_LEVEL);

BUILD_ASSERT(CONFIG_ALTERA_SOCFPGA_SDM_INIT_PRIORITY > CONFIG_ARM_SIP_SVC_SUBSYS_INIT_PRIORITY,
	     "The SDM registers with the SiP SVC service, which must come up first");

/* Mailbox command and response header */
#define ALTERA_SDM_MBOX_HDR_CODE     GENMASK(10, 0)
#define ALTERA_SDM_MBOX_HDR_INDIRECT BIT(11)
#define ALTERA_SDM_MBOX_HDR_LEN      GENMASK(22, 12)

/* Registers a1 to a7 of a SiP SVC call, a1 to a3 of its result */
#define ALTERA_SDM_SMC_ARGS    7U
#define ALTERA_SDM_SMC_RESULTS 3U

struct altera_sdm_config {
	char *sip_svc_method;
};

/* The request in flight, filled by the response callback */
struct altera_sdm_xfer {
	struct k_sem done;
	uint32_t smc_status;
	unsigned long smc_result[ALTERA_SDM_SMC_RESULTS + 1U];
	uint32_t resp_len;
};

struct altera_sdm_data {
	void *ctrl;
	uint32_t token;
	/* One request at a time holds the channel open */
	struct k_mutex lock;
	/* The request whose response is awaited; a response to any other is late */
	struct k_spinlock inflight_lock;
	struct altera_sdm_xfer *inflight;
};

/*
 * The response of the awaited request completes it. A response that arrives
 * after its request timed out is dropped here, and the request it belonged to
 * is not touched, as its memory may be gone: it is only compared by address.
 * The response buffer belongs to whoever gets it last: the waiting caller,
 * this callback, or the service when the channel is already closed.
 */
static void altera_sdm_callback(uint32_t token, struct sip_svc_response *response)
{
	const struct device *dev = DEVICE_DT_INST_GET(0);
	struct altera_sdm_data *data = dev->data;
	struct altera_sdm_xfer *xfer;
	k_spinlock_key_t key;

	ARG_UNUSED(token);

	if (response == NULL) {
		return;
	}

	xfer = response->priv_data;

	key = k_spin_lock(&data->inflight_lock);
	if (xfer != NULL && data->inflight == xfer) {
		data->inflight = NULL;
		xfer->smc_status = SIP_SVC_PROTO_HEADER_GET_CODE(response->header);
		xfer->smc_result[0] = response->a0;
		xfer->smc_result[1] = response->a1;
		xfer->smc_result[2] = response->a2;
		xfer->smc_result[3] = response->a3;
		xfer->resp_len = response->resp_data_size / sizeof(uint32_t);
		k_spin_unlock(&data->inflight_lock, key);
		k_sem_give(&xfer->done);
		return;
	}

	k_spin_unlock(&data->inflight_lock, key);
	LOG_WRN("Late response dropped");
	k_free((void *)(uintptr_t)response->resp_data_addr);
}

/*
 * Send a request through the channel and wait for its response. The service
 * frees the command buffer of a request it accepts. On a timeout the request
 * is abandoned to its late response, which then owns the response buffer.
 */
static int altera_sdm_transfer(const struct device *dev, struct sip_svc_request *request,
			       struct altera_sdm_xfer *xfer, k_timeout_t timeout)
{
	struct altera_sdm_data *data = dev->data;
	k_spinlock_key_t key;
	int ret;

	ret = k_mutex_lock(&data->lock, timeout);
	if (ret != 0) {
		return ret;
	}

	ret = sip_svc_open(data->ctrl, data->token, timeout);
	if (ret != 0) {
		LOG_ERR("Channel open failed (%d)", ret);
		k_mutex_unlock(&data->lock);
		/* Nothing was sent: -ETIMEDOUT is kept for a request without response */
		return (ret == -ETIMEDOUT) ? -EBUSY : ret;
	}

	request->priv_data = xfer;
	k_sem_init(&xfer->done, 0, 1);

	key = k_spin_lock(&data->inflight_lock);
	data->inflight = xfer;
	k_spin_unlock(&data->inflight_lock, key);

	ret = sip_svc_send(data->ctrl, data->token, request, altera_sdm_callback);
	if (ret < 0) {
		LOG_DBG("Send failed (%d)", ret);
		ret = (ret == -ENOMEM || ret == -ENOBUFS) ? -EBUSY : -EIO;
	} else {
		ret = (k_sem_take(&xfer->done, timeout) == 0) ? 0 : -ETIMEDOUT;
	}

	key = k_spin_lock(&data->inflight_lock);
	/* Still in flight after a timeout: abandoned. Gone: it completed just now. */
	if (data->inflight == xfer) {
		data->inflight = NULL;
	} else if (ret == -ETIMEDOUT) {
		ret = 0;
	}
	k_spin_unlock(&data->inflight_lock, key);

	if (sip_svc_close(data->ctrl, data->token, NULL) != 0) {
		LOG_ERR("Channel close failed");
	}

	k_mutex_unlock(&data->lock);

	return ret;
}

static int altera_sdm_mailbox(const struct device *dev, uint32_t cmd, const uint32_t *args,
			      size_t len, uint32_t *resp, size_t *resp_len, k_timeout_t timeout)
{
	struct sip_svc_request request = {
		.header = SIP_SVC_PROTO_HEADER(SIP_SVC_PROTO_CMD_ASYNC, 0),
		.a0 = SMC_FUNC_ID_MAILBOX_SEND_COMMAND,
	};
	struct altera_sdm_xfer xfer;
	size_t resp_words = *resp_len;
	size_t resp_size = (resp_words + 1U) * sizeof(uint32_t);
	uint32_t *cmd_buf;
	uint32_t *resp_buf;
	uint32_t header;
	int ret;

	if ((cmd & ~(ALTERA_SDM_MBOX_HDR_CODE | ALTERA_SDM_MBOX_HDR_INDIRECT)) != 0U ||
	    len >= SIP_SVP_MB_MAX_WORD_SIZE || resp_words >= SIP_SVP_MB_MAX_WORD_SIZE) {
		return -EINVAL;
	}

	cmd_buf = k_malloc((len + 1U) * sizeof(uint32_t));
	if (cmd_buf == NULL) {
		return -ENOMEM;
	}

	resp_buf = k_malloc(resp_size);
	if (resp_buf == NULL) {
		k_free(cmd_buf);
		return -ENOMEM;
	}

	cmd_buf[0] = cmd | FIELD_PREP(ALTERA_SDM_MBOX_HDR_LEN, len);
	for (size_t i = 0; i < len; i++) {
		cmd_buf[i + 1U] = args[i];
	}

	request.a2 = (uintptr_t)cmd_buf;
	request.a3 = (len + 1U) * sizeof(uint32_t);
	request.resp_data_addr = (uintptr_t)resp_buf;
	request.resp_data_size = resp_size;

	ret = altera_sdm_transfer(dev, &request, &xfer, timeout);
	if (ret == -ETIMEDOUT) {
		/* The buffers now belong to the late response */
		LOG_ERR("Command 0x%x got no response", cmd);
		return ret;
	}
	if (ret != 0) {
		k_free(resp_buf);
		k_free(cmd_buf);
		return ret;
	}

	if (xfer.smc_status != SMC_STATUS_OKAY) {
		LOG_ERR("Command 0x%x not forwarded: SMC status %u, result 0x%lx", cmd,
			xfer.smc_status, xfer.smc_result[0]);
		ret = -EIO;
	} else if (xfer.resp_len == 0U) {
		LOG_ERR("Command 0x%x got an empty response", cmd);
		ret = -EIO;
	} else {
		header = resp_buf[0];
		ret = FIELD_GET(ALTERA_SDM_MBOX_HDR_CODE, header);
		if (ret != 0) {
			LOG_DBG("Command 0x%x rejected: 0x%x", cmd, ret);
		}

		/* The header counts the words the SDM sent, the buffer holds what fit */
		*resp_len = FIELD_GET(ALTERA_SDM_MBOX_HDR_LEN, header);
		for (size_t i = 0; i < MIN(*resp_len, MIN(resp_words, xfer.resp_len - 1U)); i++) {
			resp[i] = resp_buf[i + 1U];
		}
	}

	k_free(resp_buf);

	return ret;
}

static int altera_sdm_smc(const struct device *dev, uint32_t func_id, const uint32_t *args,
			  size_t len, uint32_t *resp, size_t *resp_len, k_timeout_t timeout)
{
	struct sip_svc_request request = {
		.header = SIP_SVC_PROTO_HEADER(SIP_SVC_PROTO_CMD_SYNC, 0),
		.a0 = func_id,
	};
	unsigned long *regs[ALTERA_SDM_SMC_ARGS] = {
		&request.a1, &request.a2, &request.a3, &request.a4,
		&request.a5, &request.a6, &request.a7,
	};
	struct altera_sdm_xfer xfer;
	size_t resp_words = *resp_len;
	int ret;

	if (len > ALTERA_SDM_SMC_ARGS) {
		return -EINVAL;
	}

	for (size_t i = 0; i < len; i++) {
		*regs[i] = args[i];
	}

	ret = altera_sdm_transfer(dev, &request, &xfer, timeout);
	if (ret != 0) {
		if (ret == -ETIMEDOUT) {
			LOG_ERR("Call 0x%x got no response", func_id);
		}
		return ret;
	}

	*resp_len = ALTERA_SDM_SMC_RESULTS;
	for (size_t i = 0; i < MIN(resp_words, ALTERA_SDM_SMC_RESULTS); i++) {
		resp[i] = (uint32_t)xfer.smc_result[i + 1U];
	}

	if (xfer.smc_status != SMC_STATUS_OKAY) {
		LOG_DBG("Call 0x%x failed: SMC status %u, result 0x%lx", func_id, xfer.smc_status,
			xfer.smc_result[0]);
	}

	return xfer.smc_status;
}

int altera_sdm_send(const struct device *dev, enum altera_sdm_call call, uint32_t cmd,
		    const uint32_t *args, size_t len, uint32_t *resp, size_t *resp_len,
		    k_timeout_t timeout)
{
	if (resp_len == NULL || (len > 0U && args == NULL) || (*resp_len > 0U && resp == NULL)) {
		return -EINVAL;
	}

	switch (call) {
	case ALTERA_SDM_CALL_MAILBOX:
		return altera_sdm_mailbox(dev, cmd, args, len, resp, resp_len, timeout);
	case ALTERA_SDM_CALL_SMC:
		return altera_sdm_smc(dev, cmd, args, len, resp, resp_len, timeout);
	default:
		return -EINVAL;
	}
}

static int altera_sdm_init(const struct device *dev)
{
	const struct altera_sdm_config *config = dev->config;
	struct altera_sdm_data *data = dev->data;

	data->ctrl = sip_svc_get_controller(config->sip_svc_method);
	if (data->ctrl == NULL) {
		LOG_ERR("SiP SVC controller %s not found", config->sip_svc_method);
		return -ENODEV;
	}

	data->token = sip_svc_register(data->ctrl, NULL);
	if (data->token == SIP_SVC_ID_INVALID) {
		LOG_ERR("SiP SVC client registration failed");
		return -EINVAL;
	}

	k_mutex_init(&data->lock);

	return 0;
}

static const struct altera_sdm_config altera_sdm_config_0 = {
	.sip_svc_method = DT_PROP(DT_INST_PHANDLE(0, sip_svc), method),
};

static struct altera_sdm_data altera_sdm_data_0;

DEVICE_DT_INST_DEFINE(0, altera_sdm_init, NULL, &altera_sdm_data_0, &altera_sdm_config_0,
		      POST_KERNEL, CONFIG_ALTERA_SOCFPGA_SDM_INIT_PRIORITY, NULL);
