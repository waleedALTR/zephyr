/*
 * Copyright (c) 2023, Intel Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef ZEPHYR_DRIVERS_FPGA_ALTERA_AGILEX_CONFIG_H_
#define ZEPHYR_DRIVERS_FPGA_ALTERA_AGILEX_CONFIG_H_

#include <zephyr/kernel.h>

#define ALTERA_MBOX_CMD_CODE_OFFSET 0x00
#define ALTERA_MBOX_CMD_ID_MASK     0x7FF

#define ALTERA_MBOX_CMD_MODE_OFFSET 0x0B
#define ALTERA_MBOX_CMD_MODE_MASK   0x800

#define ALTERA_MBOX_DATA_LEN_OFFSET 0x0C
#define ALTERA_MBOX_DATA_LEN_MASK   0xFFF000

#define ALTERA_RECONFIG_DIRECT_COUNT_OFFSET 0x00
#define ALTERA_RECONFIG_DIRECT_COUNT_MASK   0xFF

#define ALTERA_RECONFIG_INDIRECT_ARG_OFFSET 0x08
#define ALTERA_RECONFIG_INDIRECT_COUNT_MASK 0xFF00

#define ALTERA_RECONFIG_INDIRECT_RESPONSE_OFFSET 0x10
#define ALTERA_RECONFIG_RESPONSE_COUNT_MASK      0xFF0000

#define ALTERA_RECONFIG_DATA_MB_CMD_SIZE          0x10
#define ALTERA_RECONFIG_DATA_MB_CMD_INDIRECT_MODE 0x01

#define ALTERA_RECONFIG_DATA_MB_CMD_LENGTH 0x03

#define ALTERA_RECONFIG_DATA_MB_CMD_DIRECT_COUNT      0x00
#define ALTERA_RECONFIG_DATA_MB_CMD_INDIRECT_ARG      0x01
#define ALTERA_RECONFIG_DATA_MB_CMD_INDIRECT_RESPONSE 0x00
#define ALTERA_RECONFIG_STATUS_INTERVAL_DELAY_US      1000
#define ALTERA_RECONFIG_STATUS_RETRY_COUNT            20
/* First RECONFIG_DATA chunk must get an async reply; hang = SDM/ATF never responds */
#define ALTERA_RECONFIG_DATA_CHUNK_TIMEOUT_MS         30000

#define ALTERA_MBOX_CONFIG_STATUS_STATE_CONFIG 0x10000000
#define ALTERA_MBOX_CFGSTAT_VAB_BS_PREAUTH     0x20000000

#define ALTERA_FPGA_NOT_CONFIGURED_ERROR 0x02000004

#define ALTERA_MBOX_CFGSTAT_STATE_ERROR_HARDWARE  0xF0000005
#define ALTERA_RECONFIG_SOFTFUNC_STATUS_CONF_DONE BIT(0)
#define ALTERA_RECONFIG_SOFTFUNC_STATUS_INIT_DONE BIT(1)
#define ALTERA_RECONFIG_SOFTFUNC_STATUS_SEU_ERROR BIT(3)
#define ALTERA_RECONFIG_PIN_STATUS_NSTATUS        BIT(31)

#define ALTERA_MBOX_REQUEST_HEADER(cmd_id, cmd_mode, len)                                          \
	((cmd_id << ALTERA_MBOX_CMD_CODE_OFFSET) & (ALTERA_MBOX_CMD_ID_MASK)) |                    \
		((cmd_mode << ALTERA_MBOX_CMD_MODE_OFFSET) & (ALTERA_MBOX_CMD_MODE_MASK)) |        \
		((len << ALTERA_MBOX_DATA_LEN_OFFSET) & (ALTERA_MBOX_DATA_LEN_MASK))

#define ALTERA_MBOX_RECONFIG_REQUEST_DATA_FORMAT(direct_count, indirect_arg_count,                 \
						 response_arg_count)                               \
	((direct_count << ALTERA_RECONFIG_DIRECT_COUNT_OFFSET) &                                   \
	 (ALTERA_RECONFIG_DIRECT_COUNT_MASK)) |                                                    \
		((indirect_arg_count << ALTERA_RECONFIG_INDIRECT_ARG_OFFSET) &                     \
		 (ALTERA_RECONFIG_INDIRECT_COUNT_MASK)) |                                          \
		((response_arg_count << ALTERA_RECONFIG_INDIRECT_RESPONSE_OFFSET) &                \
		 (ALTERA_RECONFIG_RESPONSE_COUNT_MASK))

union mailbox_response_header {
	/* Header of the config status response */
	uint32_t header;

	struct {
		/* error_code – Field provides a basic description of whether the command
		 * succeeded or not. A successful response returns an error code of 0x0,
		 * non-zero values indicate failure
		 */
		uint32_t error_code : 11;
		/* indirect_bit - Field indicates an indirect command */
		uint32_t indirect_bit : 1;
		/* data_length - Field counts the number of word arguments which follow the
		 * response header word. The meaning of these words depends on the command
		 * code. Units are words
		 */
		uint32_t data_length : 11;
		/* reserve bit */
		uint32_t reserved_bit : 1;
		/* id - Field is returned unchanged from the matching command header and is
		 * useful for matching responses to commands along with the CLIENT
		 */
		uint32_t id : 4;
		/* client_id - Field is returned unchanged from the matching command header and
		 * is useful for matching responses to commands along with the ID
		 */
		uint32_t client_id : 4;
	} header_t;
};

union config_status_version {
	/* Version of the config status response */
	uint32_t version;

	struct {
		/* update number bits */
		uint32_t update_number : 8;
		/* minor acds release number bits */
		uint32_t minor_acds_release_number : 8;
		/* major acds release number bits */
		uint32_t major_acds_release_number : 8;
		/* qspi flash index bits */
		uint32_t qspi_flash_index : 8;
	} response_version_member;
};

union config_status_pin_status {
	uint32_t pin_status;

	struct {
		/* msel bits */
		uint32_t msel : 4;
		/* pmf data bits */
		uint32_t pmf_data : 4;
		/* reserve bits */
		uint32_t reserved_bit : 22;
		/* nconfig bits */
		uint32_t nconfig : 1;
		/* nconfig_status bits */
		uint32_t nconfig_status : 1;
	} pin_status_member;
};

/* Struct to store the fpga_config_status */
struct fpga_config_status {
	/* Response header */
	union mailbox_response_header header;
	/* Config state idle or config mode */
	uint32_t state;
	/* Version number */
	union config_status_version version;
	/* Pin status */
	union config_status_pin_status pin_status;
	/* Soft function status details */
	uint32_t soft_function_status;
	/* Location in the bitstream where the error occurred */
	uint32_t error_location;
	/* Data is non-zero only for certain errors. The contents are highly dependent
	 * on which error was reported. The meaning of this data will not be made available to
	 * customers and can only be interpreted by investigating the source code directly
	 */
	uint32_t error_details;
};

struct fm_lock_data {
	uint32_t response_status : 1;
	struct k_sem reconfig_data_sem;
	struct k_sem reconfig_data_send_done_sem;
};

struct fm_private_data {
	uint32_t reconfig_data_send_done;
	/* 1 if malloc'd by altera_send_reconfig_data(); callback must free after sem_give */
	uint32_t heap_allocated;
	struct fm_lock_data *private_data_lock;
	struct fpga_config_status config_status;
};

enum smc_cmd_code {
	/* SMC COMMAND ID to disable all the bridges */
	FPGA_ALL_BRIDGE_DISABLE = 0x00,
	/* SMC COMMAND ID to enable all the bridges */
	FPGA_ALL_BRIDGE_ENABLE = 0x01,
	/* SMC Cancel Command */
	FPGA_CANCEL = 0x03,
	/* SMC COMMAND ID to check Reconfig status to SDM via mailbox */
	FPGA_CONFIG_STATUS = 0x04,
	/* SMC COMMAND ID to send Reconfig signal to SDM via mailbox */
	FPGA_RECONFIG = 0x06,
	/* SMC COMMAND ID to send Reconfig data to SDM via mailbox */
	FPGA_RECONFIG_DATA = 0x08,
	/* SMC COMMAND ID to check Reconfig status to SDM via mailbox */
	FPGA_RECONFIG_STATUS = 0x09,
	/* Agilex5: deassert FPGA config-complete / trigger isolation (ATF 0x45) */
	/* Isolation via ATF FPGA_CONFIG_START; not sent from Zephyr. */
	FPGA_CONFIG_COMP = 0x45,
};

enum fpga_config_stages {
	/* Will init SiP SVC client services  */
	FPGA_CONFIG_INIT,
	/* FPGA cancel stage */
	FPGA_CANCEL_STAGE,
	/* Send the Reconfig command*/
	FPGA_RECONFIG_SEND,
	/* Send the bitstream data */
	FPGA_RECONFIG_DATA_SEND,
	/* Check the Reconfig status */
	FPGA_RECONFIG_CHECK_STATUS,
	/* Error / success exit stage (bridge on if success) */
	FPGA_RECONFIG_EXIT
};

enum mbox_reconfig_status_resp {
	/* Mailbox reconfig status header */
	MBOX_RECONFIG_STATUS_HEADER,
	/* Mailbox reconfig status state */
	MBOX_RECONFIG_STATUS_STATE,
	/* Mailbox reconfig status version */
	MBOX_RECONFIG_STATUS_VERSION,
	/* Mailbox reconfig status pin status */
	MBOX_RECONFIG_STATUS_PIN_STATUS,
	/* Mailbox reconfig status soft function */
	MBOX_RECONFIG_STATUS_SOFT_FUNCTION,
	/* Mailbox reconfig status error location */
	MBOX_RECONFIG_STATUS_ERROR_LOCATION,
	/* Mailbox reconfig status error details */
	MBOX_RECONFIG_STATUS_ERROR_DETAILS
};

enum mbox_reconfig_resp {
	/* Mailbox reconfig header */
	MBOX_RECONFIG_HEADER,
	/* Mailbox reconfig dma count */
	MBOX_RECONFIG_DMA_COUNT,
	/* Mailbox reconfig dma size */
	MBOX_RECONFIG_DMA_SIZE
};

#endif /* ZEPHYR_DRIVERS_FPGA_ALTERA_AGILEX_CONFIG_H_ */
