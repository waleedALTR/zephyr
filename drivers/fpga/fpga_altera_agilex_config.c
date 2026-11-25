/*
 * Copyright (c) 2026, Altera Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Altera SoC FPGA platform specific functions.
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/fpga.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/cache.h>
#include <zephyr/sip_svc/sip_svc.h>
#include <zephyr/drivers/sip_svc/sip_svc_agilex_smc.h>
#include <zephyr/drivers/sip_svc/sip_svc_agilex_mailbox.h>
#include <zephyr/drivers/sip_svc/sip_svc_proto.h>
#include "fpga_altera_agilex_config.h"

#if !DT_NODE_HAS_STATUS(DT_NODELABEL(fpga0), okay)
#error "Altera FPGA config path requires DT nodelabel fpga0 (altr,socfpga-agilex-fpga)"
#endif

#include <zephyr/drivers/sip_svc/sip_svc_agilex_mbox_ddr.h>

LOG_MODULE_REGISTER(fpga_altera_config, CONFIG_FPGA_LOG_LEVEL);

#define ALTERA_MB_CMD_ADDR_MEM_SIZE 100
#define ALTERA_MB_RESPONSE_MEM_SIZE 100
#define ALTERA_MB_CMD_WORDS         DIV_ROUND_UP(ALTERA_MB_CMD_ADDR_MEM_SIZE, sizeof(uint32_t))
#define ALTERA_MB_RESP_WORDS        DIV_ROUND_UP(ALTERA_MB_RESPONSE_MEM_SIZE, sizeof(uint32_t))
#define ALTERA_CONFIG_THREAD_PRIORITY                                                              \
	((CONFIG_ARM_SIP_SVC_SUBSYS_THREAD_PRIORITY + 1) < (CONFIG_NUM_PREEMPT_PRIORITIES - 1))    \
		? (CONFIG_ARM_SIP_SVC_SUBSYS_THREAD_PRIORITY + 1)                                  \
		: CONFIG_ARM_SIP_SVC_SUBSYS_THREAD_PRIORITY

#define ALTERA_SYNC_SMC_TIMEOUT_MS 5000

/* SDM RECONFIG_DATA addresses are offsets from the start of DRAM */
#define ALTERA_DRAM_BASE      ((uintptr_t)CONFIG_FPGA_ALTERA_SDM_DRAM_BASE)
/* The SDM fails RECONFIG_DATA that is not 16-byte aligned */
#define ALTERA_SDM_DATA_ALIGN 16U
/* Buffers the SDM reads are cleaned from the cache by line before each command */
#define ALTERA_DATA_ALIGN     ((uint32_t)CONFIG_DCACHE_LINE_SIZE)
BUILD_ASSERT(CONFIG_DCACHE_LINE_SIZE >= ALTERA_SDM_DATA_ALIGN,
	     "d-cache line size must be set and at least 16");
/* Match ATF WRITE window (FPGA_CONFIG_BUFFER_SIZE = 4). */
#define ALTERA_DATA_SLOTS        4
/*
 * Bitstream sections after the first start on a 4 KiB boundary with this
 * word, and carry their name ("IO", "CORE") in the fourth word.
 */
#define ALTERA_SECTION_MAGIC     0x97566593U
#define ALTERA_SECTION_ALIGN     0x1000U
#define ALTERA_SECTION_NAME_WORD 3U
#define ALTERA_SECTION_NAME_CORE 0x45524f43U

struct mgr_sync_smc_result {
	struct k_sem done;
	uint64_t a0;
	uint64_t a1;
	uint64_t a2;
	uint64_t a3;
};

/*
 * Credit-pipelined RECONFIG_DATA: fill the SDM credit window (dma_count,
 * capped at ALTERA_DATA_SLOTS), wait only when inflight == credits. The SDM
 * reads each chunk from DRAM, and returns the credit once it has consumed it.
 */
struct altera_data_pipe {
	uint32_t credits;
	uint32_t inflight;
	uint32_t slot;
	uint32_t chunks;
	bool last_submitted;
};

K_KERNEL_STACK_DEFINE(reconfig_thread_stack_area,
		      CONFIG_FPGA_ALTERA_PROGRAM_THREAD_STACK_SIZE);

/* Set in STATUS callback on successful full reconfig; bridges re-enabled at EXIT. */
static bool fm_reconfig_succeeded;
static uint32_t mb_client_token;
static uint32_t curr_stage;
static uint32_t fpga_reconfig_dma_count;
static uint32_t fpga_reconfig_dma_block_size;
static struct sip_svc_controller *mb_smc_dev;
static struct k_mutex config_state;
static struct k_thread config_thread_data;

/*
 * TF-A is_address_in_ddr_range() may require mailbox buffers above BL31, so
 * they are placed in the mbox_ddr region when the devicetree defines one.
 */
static SOCFPGA_MBOX_DDR uint32_t mbox_cmd_buf[ALTERA_MB_CMD_WORDS]
	__aligned(CONFIG_DCACHE_LINE_SIZE);
static SOCFPGA_MBOX_DDR uint32_t mbox_resp_buf[ALTERA_MB_RESP_WORDS]
	__aligned(CONFIG_DCACHE_LINE_SIZE);
static SOCFPGA_MBOX_DDR uint32_t mbox_cancel_cmd __aligned(4);
static SOCFPGA_MBOX_DDR uint32_t mbox_data_cmd[ALTERA_DATA_SLOTS][ALTERA_MB_CMD_WORDS]
	__aligned(CONFIG_DCACHE_LINE_SIZE);
static SOCFPGA_MBOX_DDR uint32_t mbox_data_resp[ALTERA_DATA_SLOTS][ALTERA_MB_RESP_WORDS]
	__aligned(CONFIG_DCACHE_LINE_SIZE);

static struct fm_private_data altera_data_priv[ALTERA_DATA_SLOTS];
static uint8_t altera_data_slot_used[ALTERA_DATA_SLOTS];
/* Must outlive sip_svc callbacks for inflight DATA chunks. */
static struct fm_lock_data altera_data_sync_lock;
static struct altera_data_pipe altera_pipe;

/* Mailbox state of the sequence in progress, serialized by config_state */
static struct fm_lock_data seq_lock;
static struct fm_private_data seq_priv;

/*
 * Chunked load: the SDM reads RECONFIG_DATA from DRAM after the command is
 * sent, so each chunk is sent from the caller's buffer and fpga_load() returns
 * only once the SDM has consumed all of it.
 */
static bool altera_stream_active;
static void altera_sync_smc_cb(uint32_t c_token, struct sip_svc_response *response)
{
	struct mgr_sync_smc_result *r;

	ARG_UNUSED(c_token);
	if (!response || !response->priv_data) {
		return;
	}
	r = response->priv_data;
	r->a0 = response->a0;
	r->a1 = response->a1;
	r->a2 = response->a2;
	r->a3 = response->a3;
	k_sem_give(&r->done);
}

/*
 * Program SDM BE remapper via INTEL_SIP_SMC_FPGA_CONFIG_START (same as U-Boot).
 * Stock BL31 remapper_init() writes AR/AW=DRAM_BASE here; SDM_REMAPPER_CONFIG
 * enable is a no-op on stock ATF. Zephyr still owns V2 CANCEL/RECONFIG/DATA
 * after this (START's RECONFIG session is cancelled below).
 * a1=1 matches U-Boot intel_sdm_mb_load().
 */
static int altera_fpga_config_start(void)
{
	struct sip_svc_request request = {0};
	struct mgr_sync_smc_result res;
	int32_t tid;

	if (!mb_smc_dev) {
		return -ENODEV;
	}

	k_sem_init(&res.done, 0, 1);
	res.a0 = SMC_STATUS_ERROR;
	res.a1 = 0;
	res.a2 = 0;
	res.a3 = 0;

	request.header = SIP_SVC_PROTO_HEADER(SIP_SVC_PROTO_CMD_SYNC, 0);
	request.a0 = SMC_FUNC_ID_FPGA_CONFIG_START;
	request.a1 = 1U;
	request.priv_data = &res;

	tid = sip_svc_send(mb_smc_dev, mb_client_token, &request, altera_sync_smc_cb);
	if (tid == SIP_SVC_ID_INVALID) {
		return -EBUSY;
	}
	if (k_sem_take(&res.done, K_MSEC(ALTERA_SYNC_SMC_TIMEOUT_MS)) != 0) {
		return -ETIMEDOUT;
	}
	if (res.a0 != SMC_STATUS_OKAY) {
		LOG_ERR("FPGA_CONFIG_START failed a0=0x%llx", res.a0);
		return -EIO;
	}
	LOG_DBG("FPGA_CONFIG_START ok a0=0x%llx", res.a0);
	return 0;
}

/**
 * @brief Open session the SiP svc client
 *
 * @return 0 on success or negative value on fail
 */
static int32_t altera_svc_client_open(void)
{
	/* Do not hang forever if mailbox shell still holds SINGLY_OPEN. */
	k_timeout_t timeout = K_MSEC(5000);

	if (!mb_smc_dev) {
		LOG_ERR("Mailbox client is not registered");
		return -ENODEV;
	}

	if (sip_svc_open(mb_smc_dev, mb_client_token, timeout)) {
		LOG_ERR("Mailbox client open fail (SiP held by another client? "
			"try 'mailbox close')");
		return -ENODEV;
	}

	return 0;
}

/**
 * @brief Init the sip_svc client
 *	first it will register the client then it will open the client
 *
 * @return 0 on success or negative value on fail
 */
static int32_t altera_fpga_config_init(void)
{
	if (mb_smc_dev) {
		LOG_DBG("Mailbox client already registered");
		return 0;
	}

	mb_smc_dev = sip_svc_get_controller("smc");
	if (!mb_smc_dev) {
		LOG_ERR("Arm SiP service not found");
		return -ENODEV;
	}

	mb_client_token = sip_svc_register(mb_smc_dev, NULL);
	if (mb_client_token == SIP_SVC_ID_INVALID) {
		mb_smc_dev = NULL;
		LOG_ERR("Mailbox client register fail");
		return -EINVAL;
	}

	curr_stage = FPGA_CONFIG_INIT;
	k_mutex_init(&config_state);

	return 0;
}

/**
 * @brief Close the svc client
 *
 * @return 0 on success or negative value on fail
 */
static int32_t altera_svc_client_close(void)
{
	int32_t err = 0;
	uint32_t cmd_size = sizeof(uint32_t);
	struct sip_svc_request request;
	uint32_t *cmd_addr;

	if (!mb_smc_dev) {
		LOG_ERR("Mailbox client is not registered");
		return 0;
	}

	mbox_cancel_cmd = MAILBOX_CANCEL_COMMAND;
	cmd_addr = &mbox_cancel_cmd;

	request.header = SIP_SVC_PROTO_HEADER(SIP_SVC_PROTO_CMD_ASYNC, 0);
	request.a0 = SMC_FUNC_ID_MAILBOX_SEND_COMMAND;
	request.a1 = 0;
	request.a2 = (uint64_t)cmd_addr;
	request.a3 = (uint64_t)cmd_size;
	request.a4 = 0;
	request.a5 = 0;
	request.a6 = 0;
	request.a7 = 0;
	request.resp_data_addr = (uint64_t)NULL;
	request.resp_data_size = 0;
	request.priv_data = NULL;

	err = sip_svc_close(mb_smc_dev, mb_client_token, &request);
	if (err) {
		LOG_ERR("Mailbox client close fail (%d)", err);
	}

	curr_stage = FPGA_CONFIG_INIT;
	return err;
}

/* SDM mailbox response codes (see U-Boot mailbox_s10.h ALT_SDM_MBOX_RESP_CODE) */
static const char *altera_mbox_err_str(uint32_t mbox_err)
{
	switch (mbox_err) {
	case 0x0U:
		return " (OK)";
	case 0x8U:
		return " (CLIENT_ID_NO_MATCH — no open RECONFIG for this client)";
	case 0x9U:
		return " (INVALID_ADDR)";
	case 0xBU:
		return " (TIMEOUT)";
	case 0xCU:
		return " (HW_NOT_RDY)";
	case 0x3FFU:
		return " (GENERIC_RESPONSE_ERROR)";
	default:
		return "";
	}
}

/**
 * @brief Call back function which we receive when we send the data
 * based on the current stage it will collect the data
 *
 * @param[in] c_token Token id for our svc services
 * @param[in] res Buffer will contain the response
 * @param[in] size Size of the response
 *
 * @return void
 */
static void altera_cmd_send_callback(uint32_t c_token, struct sip_svc_response *response)
{
	if (response == NULL) {
		return;
	}

	uint32_t *resp_data = NULL;
	uint32_t resp_len = 0;
	uint32_t i = 0;
	struct fm_private_data *private_data = (struct fm_private_data *)response->priv_data;
	union mailbox_response_header response_header;

	response_header.header = 0;

	LOG_DBG("sip_svc send command callback\n");
	LOG_DBG("\tresponse data=\n");
	LOG_DBG("\theader=%08x\n", response->header);
	LOG_DBG("\ta0=%016lx\n", response->a0);
	LOG_DBG("\ta1=%016lx\n", response->a1);
	LOG_DBG("\ta2=%016lx\n", response->a2);
	LOG_DBG("\ta3=%016lx\n", response->a3);

	/*
	 * ATF V2 mailbox poll returns:
	 *   a0 == 0            → SMC OK (parse mbox header for SDM err)
	 *   a0 > 0 small       → SMC protocol (REJECT/BUSY/…)
	 *   a0 < 0             → SDM mbox err as -code (e.g. -1023 = 0x3FF)
	 * Do not call negative codes "SMC rejected / MBOX_DDR".
	 */
	if (response->a0 != 0 && response->a0 != SMC_STATUS_OKAY) {
		uint32_t hdr = 0;

		if (response->resp_data_addr && response->resp_data_size >= sizeof(uint32_t)) {
			hdr = *(uint32_t *)response->resp_data_addr;
		}
		if ((long)response->a0 < 0) {
			uint32_t mbox_err = (uint32_t)(-(long)response->a0);

			LOG_ERR("SDM mailbox err=0x%x a0=%ld stage=%u hdr=0x%x "
				"client=%u job=%u len=%u%s",
				mbox_err, (long)response->a0, curr_stage, hdr,
				SIP_SVC_MB_HEADER_GET_CLIENT_ID(hdr),
				(hdr >> SIP_SVP_MB_HEADER_JOB_ID_OFFSET) &
					SIP_SVP_MB_HEADER_JOB_ID_MASK,
				SIP_SVC_MB_HEADER_GET_LENGTH(hdr), altera_mbox_err_str(mbox_err));
		} else {
			LOG_ERR("SMC status a0=%ld stage=%u hdr=0x%x",
				(long)response->a0, curr_stage, hdr);
		}
		if (curr_stage == FPGA_RECONFIG_SEND || curr_stage == FPGA_RECONFIG_DATA_SEND ||
		    curr_stage == FPGA_CANCEL_STAGE) {
			curr_stage = FPGA_RECONFIG_EXIT;
		}
		if (private_data && private_data->private_data_lock) {
			private_data->private_data_lock->response_status = true;
			k_sem_give(&private_data->private_data_lock->reconfig_data_sem);
			if (private_data->reconfig_data_send_done) {
				k_sem_give(&private_data->private_data_lock
						    ->reconfig_data_send_done_sem);
			}
			for (i = 0; i < ALTERA_DATA_SLOTS; i++) {
				if (&altera_data_priv[i] == private_data) {
					altera_data_slot_used[i] = 0;
					break;
				}
			}
		}
		return;
	}

	/* Condition to check only for the mailbox command not for the non-mailbox command */
	if (response->resp_data_size) {
		resp_data = (uint32_t *)response->resp_data_addr;
		resp_len = response->resp_data_size / 4;
		if (resp_data && resp_len) {
			response_header = (union mailbox_response_header)resp_data[0];
			for (i = 0; i < resp_len; i++) {
				LOG_DBG("\t\t[%4d] %08x\n", i, resp_data[i]);
			}
		} else {
			LOG_ERR("\t\tInvalid addr (%p) or len (%d)", resp_data, resp_len);
		}
	}
	/* Condition for non-mailbox command*/
	else {
		LOG_DBG("Response data size is Zero !!");
	}

	switch (curr_stage) {
	case FPGA_CANCEL_STAGE:
		if (response_header.header_t.error_code == 0x00 ||
		    response_header.header_t.error_code == 0x3FF ||
		    response_header.header_t.error_code == 0x2FF) {
			LOG_DBG("CANCEL ok (mbox err=0x%x) -> RECONFIG",
				response_header.header_t.error_code);
			curr_stage = FPGA_RECONFIG_SEND;
		} else {
			LOG_ERR("CANCEL failed mbox err=0x%x",
				response_header.header_t.error_code);
			curr_stage = FPGA_RECONFIG_EXIT;
		}
		break;

	case FPGA_RECONFIG_SEND:
		if (resp_data && response_header.header_t.error_code == 0x00) {
			LOG_DBG("RECONFIG resp hdr=0x%x data_len=%u resp_words=%u "
				"[%08x %08x %08x]",
				response_header.header,
				response_header.header_t.data_length, resp_len,
				resp_data[0],
				resp_len > 1 ? resp_data[1] : 0U,
				resp_len > 2 ? resp_data[2] : 0U);
			/*
			 * ATF uses response[0]/[1] after stripping the header.
			 * Zephyr keeps the header at [0]; DMA params are [1]/[2].
			 */
			if (response_header.header_t.data_length < 2 || resp_len < 3) {
				LOG_ERR("RECONFIG returned no DMA params "
					"(data_len=%u) — SDM not ready for reconfig",
					response_header.header_t.data_length);
				curr_stage = FPGA_RECONFIG_EXIT;
				break;
			}
			fpga_reconfig_dma_count = resp_data[MBOX_RECONFIG_DMA_COUNT];
			fpga_reconfig_dma_block_size = resp_data[MBOX_RECONFIG_DMA_SIZE];
			LOG_DBG("RECONFIG ok: DMA count=%u block=%u (%u bytes / ~%u KiB)",
				fpga_reconfig_dma_count, fpga_reconfig_dma_block_size,
				fpga_reconfig_dma_block_size,
				fpga_reconfig_dma_block_size / 1024U);
			if (fpga_reconfig_dma_count == 0 || fpga_reconfig_dma_block_size == 0) {
				LOG_ERR("RECONFIG returned invalid DMA params (count=%u size=%u)",
					fpga_reconfig_dma_count, fpga_reconfig_dma_block_size);
				curr_stage = FPGA_RECONFIG_EXIT;
			} else {
				curr_stage = FPGA_RECONFIG_DATA_SEND;
			}
		} else {
			LOG_ERR("RECONFIG failed mbox err=0x%x",
				response_header.header_t.error_code);
			curr_stage = FPGA_RECONFIG_EXIT;
		}
		break;

	case FPGA_RECONFIG_DATA_SEND:
		if (!private_data || !private_data->private_data_lock) {
			LOG_ERR("RECONFIG_DATA callback: null priv_data=%p lock — skip",
				private_data);
			break;
		}
		if (response_header.header_t.error_code == 0x00) {
			LOG_DBG("RECONFIG_DATA chunk reply ok (mbox_err=0 done=%d)",
				private_data->reconfig_data_send_done ? 1 : 0);
			if (private_data->reconfig_data_send_done == true) {
				LOG_DBG("RECONFIG_DATA done");
				curr_stage = FPGA_RECONFIG_CHECK_STATUS;
			}
		} else {
			LOG_ERR("RECONFIG_DATA failed mbox err=0x%x hdr=0x%x%s",
				response_header.header_t.error_code, response_header.header,
				altera_mbox_err_str(response_header.header_t.error_code));
			private_data->private_data_lock->response_status = true;
			curr_stage = FPGA_RECONFIG_EXIT;
		}

		if (private_data->reconfig_data_send_done == true) {
			k_sem_give(&(private_data->private_data_lock->reconfig_data_send_done_sem));
		}
		for (i = 0; i < ALTERA_DATA_SLOTS; i++) {
			if (&altera_data_priv[i] == private_data) {
				altera_data_slot_used[i] = 0;
				break;
			}
		}
		break;

	case FPGA_RECONFIG_CHECK_STATUS:
		if (resp_data)
			private_data->config_status.header = (union mailbox_response_header)
				resp_data[MBOX_RECONFIG_STATUS_HEADER];
		if (resp_data && response_header.header_t.error_code == 0x00) {
			if (private_data) {
				private_data->config_status.state =
					resp_data[MBOX_RECONFIG_STATUS_STATE];
				private_data->config_status.version = (union config_status_version)
					resp_data[MBOX_RECONFIG_STATUS_VERSION];
				private_data->config_status.pin_status =
					(union config_status_pin_status)
						resp_data[MBOX_RECONFIG_STATUS_PIN_STATUS];
				private_data->config_status.soft_function_status =
					resp_data[MBOX_RECONFIG_STATUS_SOFT_FUNCTION];
				private_data->config_status.error_location =
					resp_data[MBOX_RECONFIG_STATUS_ERROR_LOCATION];
				private_data->config_status.error_details =
					resp_data[MBOX_RECONFIG_STATUS_ERROR_DETAILS];

				if (!private_data->config_status.state) {
					LOG_DBG("RECONFIG_STATUS done: soft=0x%x pin=0x%x "
						"(need soft CONF_DONE|INIT_DONE=0x3)",
						private_data->config_status.soft_function_status,
						private_data->config_status.pin_status.pin_status);
					/* Full path only; bridges re-enabled at EXIT. */
					fm_reconfig_succeeded = true;
					curr_stage = FPGA_RECONFIG_EXIT;
				} else if (private_data->config_status.state !=
						   ALTERA_MBOX_CONFIG_STATUS_STATE_CONFIG &&
					   private_data->config_status.state !=
						   ALTERA_MBOX_CFGSTAT_VAB_BS_PREAUTH) {
					LOG_ERR("RECONFIG_STATUS bad state=0x%x soft=0x%x "
						"pin=0x%x err_loc=0x%x err_det=0x%x",
						private_data->config_status.state,
						private_data->config_status.soft_function_status,
						private_data->config_status.pin_status.pin_status,
						private_data->config_status.error_location,
						private_data->config_status.error_details);
					curr_stage = FPGA_RECONFIG_EXIT;
				} else {
					LOG_DBG("RECONFIG_STATUS busy state=0x%x soft=0x%x",
						private_data->config_status.state,
						private_data->config_status.soft_function_status);
				}
			}
		} else {
			LOG_ERR("RECONFIG_STATUS mbox failed err=0x%x",
				response_header.header_t.error_code);
		}

		break;

	case FPGA_RECONFIG_EXIT:
		LOG_DBG("Callback at EXIT stage");
		if (private_data && private_data->reconfig_data_send_done == true &&
		    private_data->private_data_lock) {
			k_sem_give(&(private_data->private_data_lock->reconfig_data_send_done_sem));
		}
		break;
	}

	if (private_data && private_data->private_data_lock) {
		k_sem_give(&(private_data->private_data_lock->reconfig_data_sem));
	}
}

static int32_t altera_data_pipe_init(void)
{
	struct fm_lock_data *sync_lock = &altera_data_sync_lock;

	if (fpga_reconfig_dma_count == 0 || fpga_reconfig_dma_block_size == 0) {
		LOG_ERR("Cannot send RECONFIG_DATA: DMA count=%u block=%u",
			fpga_reconfig_dma_count, fpga_reconfig_dma_block_size);
		return -EINVAL;
	}

	memset(&altera_pipe, 0, sizeof(altera_pipe));
	altera_pipe.credits = MIN(fpga_reconfig_dma_count, ALTERA_DATA_SLOTS);

	memset(sync_lock, 0, sizeof(*sync_lock));
	memset(altera_data_slot_used, 0, sizeof(altera_data_slot_used));
	k_sem_init(&sync_lock->reconfig_data_sem, 0, altera_pipe.credits);
	k_sem_init(&sync_lock->reconfig_data_send_done_sem, 0, 1);

	return 0;
}

/* Wait for a free credit and return its mailbox slot, or a negative errno */
static int32_t altera_data_slot_get(void)
{
	struct fm_lock_data *sync_lock = &altera_data_sync_lock;

	while (!sync_lock->response_status) {
		if (altera_pipe.inflight < altera_pipe.credits) {
			for (uint32_t s = 0; s < altera_pipe.credits; s++) {
				altera_pipe.slot = (altera_pipe.slot + 1U) % altera_pipe.credits;
				if (altera_data_slot_used[altera_pipe.slot] == 0U) {
					return (int32_t)altera_pipe.slot;
				}
			}
		}

		if (k_sem_take(&sync_lock->reconfig_data_sem,
			       K_MSEC(ALTERA_RECONFIG_DATA_CHUNK_TIMEOUT_MS)) != 0) {
			LOG_ERR("RECONFIG_DATA wait timeout (inflight=%u)", altera_pipe.inflight);
			return -ETIMEDOUT;
		}
		if (altera_pipe.inflight > 0U) {
			altera_pipe.inflight--;
		}
	}

	return -EIO;
}

/* Send one RECONFIG_DATA command for len bytes at sdm_addr (offset from DRAM_BASE) */
static int32_t altera_data_submit(uint32_t slot, uint32_t sdm_addr, uint32_t len, bool last)
{
	struct sip_svc_request request;
	uint32_t *cmd = mbox_data_cmd[slot];
	uint32_t *resp = mbox_data_resp[slot];
	struct fm_private_data *priv = &altera_data_priv[slot];
	int32_t tid;

	altera_data_slot_used[slot] = 1U;
	memset(cmd, 0, ALTERA_MB_CMD_WORDS * sizeof(uint32_t));
	memset(resp, 0, ALTERA_MB_RESP_WORDS * sizeof(uint32_t));
	memset(priv, 0, sizeof(*priv));
	priv->private_data_lock = &altera_data_sync_lock;
	priv->reconfig_data_send_done = last ? 1U : 0U;

	cmd[0] = ALTERA_MBOX_REQUEST_HEADER(FPGA_RECONFIG_DATA,
					    ALTERA_RECONFIG_DATA_MB_CMD_INDIRECT_MODE,
					    ALTERA_RECONFIG_DATA_MB_CMD_LENGTH);
	cmd[1] = ALTERA_MBOX_RECONFIG_REQUEST_DATA_FORMAT(
		ALTERA_RECONFIG_DATA_MB_CMD_DIRECT_COUNT, ALTERA_RECONFIG_DATA_MB_CMD_INDIRECT_ARG,
		ALTERA_RECONFIG_DATA_MB_CMD_INDIRECT_RESPONSE);
	cmd[2] = sdm_addr;
	cmd[3] = len;

	sys_cache_data_flush_range(cmd, ALTERA_RECONFIG_DATA_MB_CMD_SIZE);

	memset(&request, 0, sizeof(request));
	request.header = SIP_SVC_PROTO_HEADER(SIP_SVC_PROTO_CMD_ASYNC, 0);
	request.a0 = SMC_FUNC_ID_MAILBOX_SEND_COMMAND;
	request.a2 = (uint64_t)cmd;
	request.a3 = (uint64_t)ALTERA_RECONFIG_DATA_MB_CMD_SIZE;
	request.resp_data_addr = (uint64_t)resp;
	request.resp_data_size = ALTERA_MB_RESPONSE_MEM_SIZE;
	request.priv_data = priv;

	LOG_DBG("RECONFIG_DATA submit #%u slot=%u sdm=0x%x len=%u inflight=%u", altera_pipe.chunks,
		slot, sdm_addr, len, altera_pipe.inflight + 1U);

	tid = sip_svc_send(mb_smc_dev, mb_client_token, &request, altera_cmd_send_callback);
	if (tid == SIP_SVC_ID_INVALID) {
		altera_data_slot_used[slot] = 0U;
		LOG_ERR("RECONFIG_DATA submit failed");
		return -EBUSY;
	}

	altera_pipe.inflight++;
	altera_pipe.chunks++;
	if (last) {
		altera_pipe.last_submitted = true;
	}

	return 0;
}

/* Wait for all submitted chunks, then for the reply to the last one */
static int32_t altera_data_drain(void)
{
	struct fm_lock_data *sync_lock = &altera_data_sync_lock;
	int32_t err = 0;

	while (altera_pipe.inflight > 0U) {
		if (k_sem_take(&sync_lock->reconfig_data_sem,
			       K_MSEC(ALTERA_RECONFIG_DATA_CHUNK_TIMEOUT_MS)) != 0) {
			LOG_ERR("RECONFIG_DATA drain timeout (inflight=%u)", altera_pipe.inflight);
			return -ETIMEDOUT;
		}
		altera_pipe.inflight--;
	}

	if (altera_pipe.last_submitted && !sync_lock->response_status) {
		if (k_sem_take(&sync_lock->reconfig_data_send_done_sem,
			       K_MSEC(ALTERA_RECONFIG_DATA_CHUNK_TIMEOUT_MS)) != 0) {
			LOG_ERR("RECONFIG_DATA last-chunk done timeout");
			err = -ETIMEDOUT;
		}
	}

	if (sync_lock->response_status) {
		err = -EIO;
	}

	return err;
}

/**
 * @brief Send the reconfig data to SDM
 *
 * @param[in] buf Bitstream data chunk
 * @param[in] size Size of the buf data
 *
 * @return 0 on success or negative value on fail
 */
static int32_t altera_send_reconfig_data(char *buf, size_t size)
{
	uintptr_t phys_base = POINTER_TO_UINT(buf);
	uintptr_t sdm_base;
	uint32_t sent = 0;
	int32_t slot;
	int32_t err;

	if (phys_base < ALTERA_DRAM_BASE) {
		LOG_ERR("Bitstream addr 0x%lx below DRAM_BASE", (unsigned long)phys_base);
		return -EINVAL;
	}
	sdm_base = phys_base - (uintptr_t)ALTERA_DRAM_BASE;

	err = altera_data_pipe_init();
	if (err != 0) {
		return err;
	}

	sys_cache_data_flush_range(buf, size);

	LOG_DBG("RECONFIG_DATA: phys 0x%lx sdm 0x%lx (%zu bytes) credits=%u block=%u",
		(unsigned long)phys_base, (unsigned long)sdm_base, size, altera_pipe.credits,
		fpga_reconfig_dma_block_size);

	while (sent < size) {
		uint32_t chunk = MIN(size - sent, fpga_reconfig_dma_block_size);

		slot = altera_data_slot_get();
		if (slot < 0) {
			err = slot;
			break;
		}

		err = altera_data_submit(slot, (uint32_t)(sdm_base + sent), chunk,
					 (sent + chunk) == size);
		if (err != 0) {
			break;
		}
		sent += chunk;
	}

	/* Wait for chunks in flight also on error: their slots are reused next time */
	if (err == 0) {
		err = altera_data_drain();
	} else {
		(void)altera_data_drain();
	}

	if (err == 0) {
		LOG_DBG("RECONFIG_DATA done (%u submits, %u bytes)", altera_pipe.chunks, sent);
	}

	return err;
}

/**
 * @brief Send the data to sip_svc service layer
 *	based on the cmd_type further data will be send to SDM using mailbox
 *
 * @param[in] cmd_type Command type (Mailbox or Non-Mailbox)
 * @param[in] function_identifier Function identifier for each command type
 * @param[in] cmd_id Command id for each mailbox command
 *
 * @return 0 on success or negative value on fail
 */
static int32_t altera_smc_send(uint32_t cmd_type, uint64_t function_identifier, uint32_t cmd_id,
			       struct fm_private_data *private_data)
{
	int32_t trans_id = 0;
	uint32_t *cmd_addr = NULL;
	uint32_t *resp_addr = NULL;
	struct sip_svc_request request;

	if (!mb_smc_dev) {
		LOG_ERR("Mailbox client is not registered");
		return 0;
	}
	if (cmd_type == SIP_SVC_PROTO_CMD_ASYNC) {
		cmd_addr = mbox_cmd_buf;
		resp_addr = mbox_resp_buf;
		memset(mbox_cmd_buf, 0, sizeof(mbox_cmd_buf));
		memset(mbox_resp_buf, 0, sizeof(mbox_resp_buf));
		cmd_addr[0] = ALTERA_MBOX_REQUEST_HEADER(cmd_id, 0, 0);
	}
	request.header = SIP_SVC_PROTO_HEADER(cmd_type, 0);
	request.a0 = function_identifier;
	request.a1 = 0;
	if (cmd_type == SIP_SVC_PROTO_CMD_ASYNC) {
		request.a2 = (uint64_t)cmd_addr;
		request.a3 = 4;
	} else {
		request.a2 = cmd_id;
		request.a3 = 0;
	}
	request.a4 = 0;
	request.a5 = 0;
	request.a6 = 0;
	request.a7 = 0;

	if (cmd_type == SIP_SVC_PROTO_CMD_ASYNC) {
		request.resp_data_addr = (uint64_t)resp_addr;
		request.resp_data_size = ALTERA_MB_RESPONSE_MEM_SIZE;
		if (cmd_addr) {
			for (int32_t mbox_idx = 0; mbox_idx < request.a3 / 4; mbox_idx++) {
				LOG_DBG("\t [%d ] %08x\n", mbox_idx, cmd_addr[mbox_idx]);
			}
		}
	} else {
		request.resp_data_addr = 0;
		request.resp_data_size = 0;
	}
	request.priv_data = (void *)private_data;

	trans_id = sip_svc_send(mb_smc_dev, mb_client_token, &request, altera_cmd_send_callback);

	if (trans_id == SIP_SVC_ID_INVALID) {
		LOG_ERR("Mailbox send fail cmd_id=0x%x (no open or no free trans_id)", cmd_id);
		return -EBUSY;
	}

	LOG_DBG("Mailbox send ok: cmd_id=0x%x trans_id=%d", cmd_id, trans_id);
	return 0;
}

/* Send one mailbox command; altera_cmd_send_callback() moves curr_stage on */
static int32_t altera_reconfig_mbox_cmd(uint32_t cmd_id)
{
	int32_t ret;

	ret = altera_smc_send(SIP_SVC_PROTO_CMD_ASYNC, SMC_FUNC_ID_MAILBOX_SEND_COMMAND, cmd_id,
			      &seq_priv);
	if (ret != 0) {
		LOG_ERR("Mailbox send failed cmd_id=0x%x", cmd_id);
		return ret;
	}

	(void)k_sem_take(&seq_lock.reconfig_data_sem, K_FOREVER);

	return 0;
}

/**
 * @brief Start a full reconfiguration, up to the bitstream data
 *
 * Isolates the fabric, opens the SiP session and sends CANCEL and RECONFIG.
 * On success the SDM DMA parameters are known and curr_stage is
 * FPGA_RECONFIG_DATA_SEND. On failure nothing is left open; the bridges stay
 * off.
 *
 * @return 0 on success or negative value on fail
 */
static int32_t altera_reconfig_seq_begin(void)
{
	const struct device *fpga_dev = DEVICE_DT_GET(DT_NODELABEL(fpga0));
	int32_t ret;

	memset(&seq_priv, 0, sizeof(seq_priv));
	memset(&seq_lock, 0, sizeof(seq_lock));
	seq_priv.private_data_lock = &seq_lock;
	k_sem_init(&seq_lock.reconfig_data_sem, 0, 1);
	fm_reconfig_succeeded = false;

	if (!device_is_ready(fpga_dev)) {
		LOG_ERR("fpga0 not ready");
		return -ENODEV;
	}

	/*
	 * Full load contract: bridge off → program → bridge on.
	 * SiP sessions are serial (bridge client, then manager client).
	 * -EIO from off means fabric not ready yet (typical HPS-first); continue.
	 */
	LOG_DBG("-> BRIDGE_OFF (full load)");
	ret = fpga_off(fpga_dev);
	if (ret != 0 && ret != -EIO) {
		LOG_ERR("BRIDGE_OFF failed ret=%d", ret);
		return ret;
	}
	if (ret == -EIO) {
		LOG_DBG("BRIDGE_OFF: FPGA not ready, assume already isolated");
	}

	curr_stage = FPGA_CONFIG_INIT;

	LOG_DBG("-> CONFIG_INIT (SiP open)");
	ret = altera_svc_client_open();
	if (ret != 0) {
		LOG_ERR("CONFIG_INIT (SiP open) failed ret=%d", ret);
		return ret;
	}

	/*
	 * U-Boot path: FPGA_CONFIG_START does isolation (CONFIG_COMP), remapper,
	 * CANCEL, RECONFIG. Skip Zephyr CONFIG_COMP; CANCEL/RECONFIG below take
	 * the mailbox session for V2 DATA.
	 */
	LOG_DBG("-> FPGA_CONFIG_START");
	ret = altera_fpga_config_start();
	if (ret != 0) {
		LOG_ERR("FPGA_CONFIG_START failed ret=%d", ret);
		goto close;
	}

	LOG_DBG("-> CANCEL");
	curr_stage = FPGA_CANCEL_STAGE;
	ret = altera_reconfig_mbox_cmd(FPGA_CANCEL);
	if (ret != 0) {
		goto close;
	}
	if (curr_stage != FPGA_RECONFIG_SEND) {
		ret = -EIO;
		goto close;
	}

	LOG_DBG("-> RECONFIG");
	ret = altera_reconfig_mbox_cmd(FPGA_RECONFIG);
	if (ret != 0) {
		goto close;
	}
	if (curr_stage != FPGA_RECONFIG_DATA_SEND) {
		ret = -EIO;
		goto close;
	}

	return 0;

close:
	curr_stage = FPGA_RECONFIG_EXIT;
	(void)altera_svc_client_close();
	return ret;
}

/**
 * @brief End a reconfiguration started with altera_reconfig_seq_begin()
 *
 * When all the data went through, polls RECONFIG_STATUS until the SDM
 * reports success or failure. Closes the SiP session and re-enables the
 * bridges on success.
 *
 * @param[in] data_ok True when the whole bitstream was accepted by the SDM
 *
 * @return 0 if the FPGA is configured, negative value otherwise
 */
static int32_t altera_reconfig_seq_end(bool data_ok)
{
	uint32_t retry_count;
	int32_t ret;

	if (data_ok) {
		curr_stage = FPGA_RECONFIG_CHECK_STATUS;
		for (retry_count = 0; retry_count < ALTERA_RECONFIG_STATUS_RETRY_COUNT;
		     retry_count++) {
			k_sleep(K_MSEC(ALTERA_RECONFIG_STATUS_INTERVAL_DELAY_US));
			LOG_DBG("-> RECONFIG_STATUS poll %u/%u", retry_count + 1U,
				ALTERA_RECONFIG_STATUS_RETRY_COUNT);
			if (altera_reconfig_mbox_cmd(FPGA_RECONFIG_STATUS) != 0) {
				break;
			}
			if (curr_stage == FPGA_RECONFIG_EXIT) {
				break;
			}
		}
		if (retry_count == ALTERA_RECONFIG_STATUS_RETRY_COUNT) {
			LOG_ERR("RECONFIG_STATUS timeout after %u polls",
				ALTERA_RECONFIG_STATUS_RETRY_COUNT);
		}
	}

	curr_stage = FPGA_RECONFIG_EXIT;
	LOG_INF("FPGA config sequence finished (exit ok=%d)", fm_reconfig_succeeded);
	(void)altera_svc_client_close();

	if (!fm_reconfig_succeeded) {
		return -EIO;
	}

	/* Manager SiP closed; safe to use fpga0 bridge client. */
	LOG_DBG("-> BRIDGE_ON (full load success)");
	ret = fpga_on(DEVICE_DT_GET(DT_NODELABEL(fpga0)));
	if (ret != 0) {
		LOG_ERR("BRIDGE_ON failed ret=%d (fabric programmed, still isolated)", ret);
	}

	return 0;
}

/**
 * @brief Full FPGA reconfiguration thread (bridge off → program → bridge on).
 *
 * @param[in] p1 Bitstream location
 * @param[in] p2 Image size
 * @param[in] p3 Unused
 */
static void altera_reconfig_start(void *p1, void *p2, void *p3)
{
	char *image_ptr = (char *)p1;
	uint32_t img_size = POINTER_TO_UINT(p2);
	bool data_ok;

	ARG_UNUSED(p3);

	LOG_INF("FPGA FULL config start (V2 mailbox): image %p size %u",
		(void *)image_ptr, img_size);

	if (altera_reconfig_seq_begin() != 0) {
		return;
	}

	LOG_DBG("-> RECONFIG_DATA");
	data_ok = (altera_send_reconfig_data(image_ptr, img_size) == 0);
	if (!data_ok) {
		LOG_ERR("RECONFIG_DATA send failed");
	}

	(void)altera_reconfig_seq_end(data_ok);
}

/* Validate the Reconfig status response */
static int32_t altera_reconfig_status_validate(struct fpga_config_status *reconfig_status_resp)
{
	int32_t ret = 0;

	/* Check for any error */
	ret = reconfig_status_resp->state;
	if (ret && ret != ALTERA_MBOX_CONFIG_STATUS_STATE_CONFIG)
		return ret;

	/* Make sure nStatus is not 0 */
	ret = reconfig_status_resp->pin_status.pin_status;
	if (!(ret & ALTERA_RECONFIG_PIN_STATUS_NSTATUS))
		return ALTERA_MBOX_CFGSTAT_STATE_ERROR_HARDWARE;

	ret = reconfig_status_resp->soft_function_status;
	if (ret & ALTERA_RECONFIG_SOFTFUNC_STATUS_SEU_ERROR)
		return ALTERA_MBOX_CFGSTAT_STATE_ERROR_HARDWARE;

	if ((ret & ALTERA_RECONFIG_SOFTFUNC_STATUS_CONF_DONE) &&
	    (ret & ALTERA_RECONFIG_SOFTFUNC_STATUS_INIT_DONE) && !reconfig_status_resp->state)
		return 0; /* Configuration success */

	return ALTERA_MBOX_CONFIG_STATUS_STATE_CONFIG;
}

/* Create and start the reconfiguration thread */
static uint32_t altera_config_thread_start(char *image_ptr, uint32_t img_size)
{
	/* Will start Reconfig state from here only */
	k_tid_t config_tid =
		k_thread_create(&config_thread_data, reconfig_thread_stack_area,
				K_KERNEL_STACK_SIZEOF(reconfig_thread_stack_area),
				altera_reconfig_start, (void *)image_ptr, UINT_TO_POINTER(img_size),
				NULL, ALTERA_CONFIG_THREAD_PRIORITY, 0, K_NO_WAIT);

	if (!config_tid) {
		LOG_ERR("Failed to Create Thread !!");
		return -EINVAL;
	}

	k_thread_name_set(&config_thread_data, "fpga_config");
	LOG_DBG("Thread created successfully");
	return 0;
}

/* Called from the thread that holds config_state for the whole bitstream */
static int32_t altera_stream_end(bool data_ok)
{
	int32_t ret;

	/* Wait for chunks in flight also on error: their slots are reused next time */
	if (altera_data_drain() != 0) {
		data_ok = false;
	}

	ret = altera_reconfig_seq_end(data_ok);
	if ((ret == 0) && !data_ok) {
		ret = -EIO;
	}

	altera_stream_active = false;
	k_mutex_unlock(&config_state);

	return ret;
}

static int32_t altera_stream_begin(void)
{
	int32_t ret;

	if (k_mutex_lock(&config_state, K_NO_WAIT) != 0) {
		LOG_ERR("Failed to acquire mutex lock");
		return -EBUSY;
	}

	LOG_INF("FPGA FULL config start (V2 mailbox, chunked)");

	ret = altera_reconfig_seq_begin();
	if (ret != 0) {
		k_mutex_unlock(&config_state);
		return ret;
	}

	ret = altera_data_pipe_init();
	if (ret != 0) {
		(void)altera_reconfig_seq_end(false);
		k_mutex_unlock(&config_state);
		return ret;
	}

	altera_stream_active = true;

	return 0;
}

/*
 * The SDM stops taking RECONFIG_DATA if it runs out of data before the start
 * of the CORE section is queued, so the first chunk has to reach into it.
 */
static bool altera_reaches_core_section(const uint32_t *buf, uint32_t len)
{
	for (uint32_t off = ALTERA_SECTION_ALIGN;
	     (off + ((ALTERA_SECTION_NAME_WORD + 1U) * sizeof(uint32_t))) <= len;
	     off += ALTERA_SECTION_ALIGN) {
		const uint32_t *hdr = &buf[off / sizeof(uint32_t)];

		if ((hdr[0] == ALTERA_SECTION_MAGIC) &&
		    (hdr[ALTERA_SECTION_NAME_WORD] == ALTERA_SECTION_NAME_CORE)) {
			return true;
		}
	}

	return false;
}

/* One fpga_load() call of a chunked bitstream; a short chunk is the last one */
static int32_t altera_stream_chunk(const char *buf, uint32_t len)
{
	bool last = (len < CONFIG_FPGA_LOAD_CHUNK_SIZE);
	uintptr_t phys = POINTER_TO_UINT(buf);
	uint32_t sent = 0;
	int32_t ret = 0;

	/* The SDM takes the address as a 32-bit offset from the start of DRAM */
	if ((len > 0U) && ((phys < ALTERA_DRAM_BASE) ||
			   (((uint64_t)phys - ALTERA_DRAM_BASE + len) > (UINT64_C(1) << 32)))) {
		ret = -EFAULT;
	} else if ((len > 0U) && !IS_ALIGNED(phys, ALTERA_DATA_ALIGN)) {
		LOG_ERR("Bitstream buffer %p not %u-byte aligned", (void *)buf, ALTERA_DATA_ALIGN);
		ret = -EINVAL;
	} else if (!altera_stream_active && !last &&
		   !altera_reaches_core_section((const uint32_t *)buf, len)) {
		LOG_ERR("First %u-byte chunk ends before the CORE section of the bitstream, "
			"increase CONFIG_FPGA_LOAD_CHUNK_SIZE", len);
		ret = -EINVAL;
	} else if (!altera_stream_active) {
		ret = altera_stream_begin();
		if (ret != 0) {
			return ret;
		}
	}

	if ((ret == 0) && (len > 0U)) {
		/*
		 * Split into equal pieces of at most one DMA block: the SDM fails
		 * a tiny remainder (a 16-byte one failed with HW_NOT_RDY).
		 */
		uint32_t pieces = DIV_ROUND_UP(len, fpga_reconfig_dma_block_size);
		uint32_t piece_len = ROUND_UP(DIV_ROUND_UP(len, pieces), ALTERA_SDM_DATA_ALIGN);

		sys_cache_data_flush_range((void *)buf, len);

		while (sent < len) {
			uint32_t piece = MIN(len - sent, piece_len);
			int32_t slot = altera_data_slot_get();

			if (slot < 0) {
				ret = slot;
				break;
			}

			ret = altera_data_submit(slot, (uint32_t)(phys - ALTERA_DRAM_BASE + sent),
						 piece, last && ((sent + piece) == len));
			if (ret != 0) {
				break;
			}
			sent += piece;
		}
	}

	/* The caller reuses the buffer once this returns */
	if ((ret == 0) && !last) {
		ret = altera_data_drain();
	}

	if (ret != 0) {
		if (altera_stream_active) {
			(void)altera_stream_end(false);
		}
		return ret;
	}

	return last ? altera_stream_end(true) : 0;
}

int32_t altera_fpga_config_load(char *image_ptr, uint32_t img_size)
{
	uintptr_t phys = POINTER_TO_UINT(image_ptr);

	/* A full chunk starts or continues a bitstream, a shorter one ends it */
	if (altera_stream_active || (img_size == CONFIG_FPGA_LOAD_CHUNK_SIZE)) {
		if ((image_ptr == NULL) && (img_size != 0U)) {
			return -EFAULT;
		}

		return altera_stream_chunk(image_ptr, img_size);
	}

	if (image_ptr == NULL) {
		return -EFAULT;
	}

	if (img_size == 0U) {
		return -ENOSR;
	}

	/*
	 * The SDM takes the bitstream address as a 32-bit offset from the start
	 * of DRAM, so the whole buffer must lie in the first 4 GiB of DRAM.
	 */
	if ((phys < ALTERA_DRAM_BASE) ||
	    (((uint64_t)phys - ALTERA_DRAM_BASE + img_size) > (UINT64_C(1) << 32))) {
		return -EFAULT;
	}

	if (!IS_ALIGNED(phys, ALTERA_DATA_ALIGN)) {
		LOG_ERR("Bitstream buffer %p not %u-byte aligned", (void *)image_ptr,
			ALTERA_DATA_ALIGN);
		return -EINVAL;
	}

	if (k_mutex_lock(&config_state, K_NO_WAIT)) {
		LOG_ERR("Failed to acquire mutex lock");
		return -EBUSY;
	}

	fm_reconfig_succeeded = false;

	if (altera_config_thread_start(image_ptr, img_size)) {
		k_mutex_unlock(&config_state);
		return -EINVAL;
	}

	/*
	 * The thread runs the whole sequence: bridges off, reconfiguration,
	 * bridges on. Wait for it, so that the caller gets the result and
	 * cannot use the SiP clients while the sequence needs them.
	 */
	(void)k_thread_join(&config_thread_data, K_FOREVER);

	k_mutex_unlock(&config_state);

	return fm_reconfig_succeeded ? 0 : -EIO;
}

/* Store the fpga status in config_status_info buffer*/
static void altera_get_config_status_info(struct fpga_config_status *status,
					  char *config_status_info)
{
	int32_t ret = 0;

	if ((status->header.header_t.data_length == 0x06) &&
	    (status->header.header_t.error_code == 0x00)) {
		sprintf(config_status_info, "\n\tConfig State 0x%08x\n", status->state);
		sprintf(config_status_info + strlen(config_status_info),
			"\tConfig Version 0x%08x\n", status->version.version);
		sprintf(config_status_info + strlen(config_status_info),
			"\tConfig Version update_number 0x%02x\n",
			status->version.response_version_member.update_number);
		sprintf(config_status_info + strlen(config_status_info),
			"\tMinor_acds_release_number 0x%02x\n",
			status->version.response_version_member.minor_acds_release_number);
		sprintf(config_status_info + strlen(config_status_info),
			"\tMajor_acds_release_number 0x%02x\n",
			status->version.response_version_member.major_acds_release_number);
		sprintf(config_status_info + strlen(config_status_info),
			"\tQspi_flash_index 0x%02x\n",
			status->version.response_version_member.qspi_flash_index);

		sprintf(config_status_info + strlen(config_status_info),
			"\tConfig Pin Status 0x%08x\n", status->pin_status.pin_status);
		sprintf(config_status_info + strlen(config_status_info), "\tMSEL 0x%02x\n",
			status->pin_status.pin_status_member.msel);
		sprintf(config_status_info + strlen(config_status_info), "\tPMF_data 0x%02x\n",
			status->pin_status.pin_status_member.pmf_data);
		sprintf(config_status_info + strlen(config_status_info), "\tnconfig 0x%02x\n",
			status->pin_status.pin_status_member.nconfig);
		sprintf(config_status_info + strlen(config_status_info),
			"\tnconfig_status 0x%02x\n",
			status->pin_status.pin_status_member.nconfig_status);

		sprintf(config_status_info + strlen(config_status_info),
			"\tConfig Soft Function Status 0x%08x\n", status->soft_function_status);
		sprintf(config_status_info + strlen(config_status_info),
			"\tConfig Error location 0x%08x\n", status->error_location);

		ret = altera_reconfig_status_validate(status);
		if (!ret) {
			sprintf(config_status_info + strlen(config_status_info),
				"\nFPGA Configuration OK ...\n");
		} else {
			sprintf(config_status_info + strlen(config_status_info),
				"\nFPGA Configuration Failed ...\n");
		}
	} else if (status->header.header_t.error_code == 0x2FF) {
		sprintf(config_status_info, "No reply will be provided. Query from proper client "
					    "OR Start Reconfig first");
	} else if (status->header.header_t.error_code == 0x04) {
		sprintf(config_status_info, "Invalid length or Indirect setting in header");
	} else {
		sprintf(config_status_info, "Invalid header");
	}
}

/* Will send the SMC command to check the status of the FPGA configuration */
int32_t altera_fpga_config_status_detail(void *config_status_buf)
{
	int32_t ret = 0;
	struct fm_private_data priv_data;
	struct fm_lock_data lock;

	if (!config_status_buf) {
		return -ENOMEM;
	}

	if (k_mutex_lock(&config_state, K_NO_WAIT)) {
		LOG_ERR("Failed to acquire mutex lock");
		return -EBUSY;
	}

	memset(&priv_data, 0, sizeof(priv_data));
	memset(&lock, 0, sizeof(lock));
	priv_data.private_data_lock = &lock;
	k_sem_init(&(priv_data.private_data_lock->reconfig_data_sem), 0, 1);

	ret = altera_svc_client_open();
	if (ret) {
		LOG_ERR("Client open Failed !!");
		k_mutex_unlock(&config_state);
		return ret;
	}

	curr_stage = FPGA_RECONFIG_CHECK_STATUS;

	if (altera_smc_send(SIP_SVC_PROTO_CMD_ASYNC, SMC_FUNC_ID_MAILBOX_SEND_COMMAND,
			    FPGA_RECONFIG_STATUS, &priv_data)) {
		LOG_ERR("Failed to send the Mailbox Command !!");
		ret = -ECANCELED;
	} else {
		k_sem_take(&(priv_data.private_data_lock->reconfig_data_sem), K_FOREVER);
		altera_get_config_status_info(&priv_data.config_status, config_status_buf);
	}

	if (altera_svc_client_close()) {
		LOG_ERR("SIP SVC client closing failed");
	}

	k_mutex_unlock(&config_state);

	return ret;
}

SYS_INIT(altera_fpga_config_init, POST_KERNEL, CONFIG_APPLICATION_INIT_PRIORITY);
