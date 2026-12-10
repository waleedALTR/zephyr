/*
 * Copyright (c) 2024, Intel Corporation.
 * Copyright (c) 2026, Altera Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_FPGA_FPGA_ALTERA_AGILEX_BRIDGE_H_
#define ZEPHYR_DRIVERS_FPGA_FPGA_ALTERA_AGILEX_BRIDGE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

/* Words of a configuration status response */
#define ALTERA_FPGA_STATUS_WORDS          6
#define ALTERA_FPGA_STATUS_STATE          0
#define ALTERA_FPGA_STATUS_PIN            2
#define ALTERA_FPGA_STATUS_SOFTFUNC       3
#define ALTERA_FPGA_STATUS_ERROR_LOCATION 4
#define ALTERA_FPGA_STATUS_ERROR_DETAILS  5

/* Words of the RECONFIG response: transfers in flight and block size the SDM accepts */
#define ALTERA_FPGA_RECONFIG_WORDS 2
#define ALTERA_FPGA_RECONFIG_COUNT 0
#define ALTERA_FPGA_RECONFIG_BLOCK 1

/* RECONFIG_DATA argument: the block is one indirect descriptor */
#define ALTERA_FPGA_RECONFIG_DATA_FORMAT 0x100U

/* The HPS to FPGA, LW HPS to FPGA and FPGA to HPS bridges */
#define ALTERA_FPGA_BRIDGE_MASK 0x0FU

/* The SDM answers a command at once, a bitstream block takes longer */
#define ALTERA_FPGA_CMD_TIMEOUT  K_SECONDS(5)
#define ALTERA_FPGA_DATA_TIMEOUT K_SECONDS(30)

/* The SDM takes up to a minute to configure a large fabric */
#define ALTERA_FPGA_RECONFIG_POLL_INTERVAL K_MSEC(500)
#define ALTERA_FPGA_RECONFIG_POLL_COUNT    120

/*
 * The SDM takes RECONFIG_DATA addresses as 32-bit offsets from the start of
 * DRAM where TF-A programs the SDM address remapper, as absolute addresses
 * otherwise.
 */
#define ALTERA_FPGA_SDM_DRAM_BASE ((uintptr_t)CONFIG_ALTERA_FPGA_DRAM_BASE)

/* The SDM fails RECONFIG_DATA from an address that is not 16-byte aligned */
#define ALTERA_FPGA_SDM_DATA_ALIGN 16U

struct altera_fpga_config {
	/* Secure Device Manager the commands are sent through */
	const struct device *sdm;
	/* Soft IP in the fabric: the enabled child nodes with a compatible, then NULL */
	const struct device *const *children;
	size_t num_children;
};

struct altera_fpga_data {
	/* Held for a whole load, from the first call of a stream to the last */
	struct k_mutex load_lock;
	/* Largest RECONFIG_DATA block the SDM accepts */
	uint32_t block_size_max;
	/* A stream is in progress, and how much of its first block is collected or sent */
	bool streaming;
	bool first_sent;
	uint32_t first_len;
};

#endif /* ZEPHYR_DRIVERS_FPGA_FPGA_ALTERA_AGILEX_BRIDGE_H_ */
