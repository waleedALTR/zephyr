/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Altera SoC FPGA Secure Device Manager mailbox API
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_FIRMWARE_ALTERA_SDM_ALTERA_SDM_H_
#define ZEPHYR_INCLUDE_DRIVERS_FIRMWARE_ALTERA_SDM_ALTERA_SDM_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup altera_sdm_interface Altera SoC FPGA Secure Device Manager
 * @ingroup io_interfaces
 *
 * The Secure Device Manager answers mailbox commands for device
 * configuration, monitoring, QSPI flash access, remote system update and
 * the crypto services. This driver sends them through the SiP SVC service
 * of the EL3 firmware and returns the response; the drivers of those
 * services build on it. Urgent commands are not available on that path.
 * The same client also makes the plain SiP SVC calls the EL3 firmware
 * serves itself, such as switching the HPS bridges.
 * @{
 */

/** @name Mailbox commands */
/** @{ */
#define ALTERA_SDM_CMD_NOOP                   0x00U
#define ALTERA_SDM_CMD_SYNC                   0x01U
#define ALTERA_SDM_CMD_RESTART                0x02U
#define ALTERA_SDM_CMD_CANCEL                 0x03U
#define ALTERA_SDM_CMD_CONFIG_STATUS          0x04U
#define ALTERA_SDM_CMD_RECONFIG               0x06U
#define ALTERA_SDM_CMD_RECONFIG_MSEL          0x07U
#define ALTERA_SDM_CMD_RECONFIG_DATA          0x08U
#define ALTERA_SDM_CMD_RECONFIG_STATUS        0x09U
#define ALTERA_SDM_CMD_VAB_SRC_CERT           0x0BU
#define ALTERA_SDM_CMD_GET_IDCODE             0x10U
#define ALTERA_SDM_CMD_GET_CHIPID             0x12U
#define ALTERA_SDM_CMD_GET_USERCODE           0x13U
#define ALTERA_SDM_CMD_HWMON_READVOLT         0x18U
#define ALTERA_SDM_CMD_HWMON_READTEMP         0x19U
#define ALTERA_SDM_CMD_QSPI_OPEN              0x32U
#define ALTERA_SDM_CMD_QSPI_CLOSE             0x33U
#define ALTERA_SDM_CMD_QSPI_SET_CS            0x34U
#define ALTERA_SDM_CMD_QSPI_ERASE             0x38U
#define ALTERA_SDM_CMD_QSPI_WRITE             0x39U
#define ALTERA_SDM_CMD_QSPI_READ              0x3AU
#define ALTERA_SDM_CMD_QSPI_DIRECT            0x3BU
#define ALTERA_SDM_CMD_SEU_ERR_READ           0x3CU
#define ALTERA_SDM_CMD_SAFE_INJECT_SEU_ERR    0x41U
#define ALTERA_SDM_CMD_FPGA_CONFIG_COMP       0x45U
#define ALTERA_SDM_CMD_REBOOT_HPS             0x47U
#define ALTERA_SDM_CMD_GET_SUBPARTITION_TABLE 0x5AU
#define ALTERA_SDM_CMD_RSU_STATUS             0x5BU
#define ALTERA_SDM_CMD_RSU_UPDATE             0x5CU
#define ALTERA_SDM_CMD_HPS_STAGE_NOTIFY       0x5DU
#define ALTERA_SDM_CMD_RSU_GET_DEVICE_INFO    0x74U
#define ALTERA_SDM_CMD_FCS_GET_PROVISION      0x7BU
#define ALTERA_SDM_CMD_FCS_CNTR_SET_PREAUTH   0x7CU
#define ALTERA_SDM_CMD_FCS_ENCRYPT_REQ        0x7EU
#define ALTERA_SDM_CMD_FCS_DECRYPT_REQ        0x7FU
#define ALTERA_SDM_CMD_FCS_RANDOM_GEN         0x80U
#define ALTERA_SDM_CMD_FCS_AES_CRYPT_REQ      0x81U
#define ALTERA_SDM_CMD_FCS_GET_DIGEST_REQ     0x82U
#define ALTERA_SDM_CMD_FCS_MAC_VERIFY_REQ     0x83U
#define ALTERA_SDM_CMD_FCS_ECDSA_HASH_SIGN    0x84U
#define ALTERA_SDM_CMD_FCS_ECDSA_DATA_SIGN    0x85U
#define ALTERA_SDM_CMD_FCS_ECDSA_HASH_VERIFY  0x86U
#define ALTERA_SDM_CMD_FCS_ECDSA_DATA_VERIFY  0x87U
#define ALTERA_SDM_CMD_FCS_ECDSA_GET_PUBKEY   0x88U
#define ALTERA_SDM_CMD_FCS_ECDH_REQUEST       0x89U
#define ALTERA_SDM_CMD_FCS_HKDF_REQUEST       0x8BU
#define ALTERA_SDM_CMD_FCS_OPEN_CS_SESSION    0xA0U
#define ALTERA_SDM_CMD_FCS_CLOSE_CS_SESSION   0xA1U
#define ALTERA_SDM_CMD_FCS_IMPORT_CS_KEY      0xA5U
#define ALTERA_SDM_CMD_FCS_EXPORT_CS_KEY      0xA6U
#define ALTERA_SDM_CMD_FCS_REMOVE_CS_KEY      0xA7U
#define ALTERA_SDM_CMD_FCS_GET_CS_KEY_INFO    0xA8U
#define ALTERA_SDM_CMD_FCS_CREATE_CS_KEY      0xA9U
#define ALTERA_SDM_CMD_GET_ATTESTATION_CERT   0x181U
#define ALTERA_SDM_CMD_GET_MEASUREMENT        0x183U
#define ALTERA_SDM_CMD_GET_DEVICEID           0x500U
/** @} */

/** ORed into a mailbox command whose arguments describe buffers the SDM reads or writes itself */
#define ALTERA_SDM_INDIRECT BIT(11)

/** @name Response error codes, returned by altera_sdm_send() for a mailbox command */
/** @{ */
#define ALTERA_SDM_RESP_INVALID_CMD        0x01U
#define ALTERA_SDM_RESP_UNKNOWN_BR         0x02U
#define ALTERA_SDM_RESP_UNKNOWN            0x03U
#define ALTERA_SDM_RESP_NOT_CONFIGURED     0x100U
#define ALTERA_SDM_RESP_DEVICE_BUSY        0x1FFU
#define ALTERA_SDM_RESP_NO_VALID_RESP      0x2FFU
#define ALTERA_SDM_RESP_ERROR              0x3FFU
/** @} */

/** @name Configuration states */
/** @{ */
#define ALTERA_SDM_CFGSTAT_IDLE            0x00000000U
#define ALTERA_SDM_CFGSTAT_CONFIG          0x10000000U
#define ALTERA_SDM_CFGSTAT_VAB_PREAUTH     0x20000000U
#define ALTERA_SDM_CFGSTAT_FAILACK         0x08000000U
#define ALTERA_SDM_CFGSTAT_ERROR_INVALID   0xF0000001U
#define ALTERA_SDM_CFGSTAT_ERROR_CORRUPT   0xF0000002U
#define ALTERA_SDM_CFGSTAT_ERROR_AUTH      0xF0000003U
#define ALTERA_SDM_CFGSTAT_ERROR_CORE_IO   0xF0000004U
#define ALTERA_SDM_CFGSTAT_ERROR_HARDWARE  0xF0000005U
#define ALTERA_SDM_CFGSTAT_ERROR_FAKE      0xF0000006U
#define ALTERA_SDM_CFGSTAT_ERROR_BOOT_INFO 0xF0000007U
#define ALTERA_SDM_CFGSTAT_ERROR_QSPI      0xF0000008U
/** @} */

/** @name Configuration status bits */
/** @{ */
#define ALTERA_SDM_SOFTFUNC_CONF_DONE BIT(0)
#define ALTERA_SDM_SOFTFUNC_INIT_DONE BIT(1)
#define ALTERA_SDM_SOFTFUNC_SEU_ERROR BIT(3)
#define ALTERA_SDM_PIN_NSTATUS        BIT(31)
/** @} */

/** What altera_sdm_send() sends */
enum altera_sdm_call {
	/** A mailbox command to the SDM, one of the ALTERA_SDM_CMD values */
	ALTERA_SDM_CALL_MAILBOX,
	/** A SiP SVC function of the EL3 firmware, one of the SMC_FUNC_ID values */
	ALTERA_SDM_CALL_SMC,
};

/**
 * @brief Send a mailbox command or a SiP SVC call and wait for the result
 *
 * For a mailbox command the header is built from @p cmd and @p len, and
 * the response words that follow the response header are copied to
 * @p resp. For a SiP SVC call @p args are the registers a1 to a7 and the
 * result registers a1 to a3 are copied to @p resp. In both cases at most
 * the capacity given in @p resp_len is copied, and @p resp_len receives
 * the number of words the other side produced whether they fit or not.
 *
 * @param dev Secure Device Manager device
 * @param call Mailbox command or SiP SVC call
 * @param cmd Mailbox command, with ALTERA_SDM_INDIRECT when its arguments are
 *            buffer descriptors, or SiP SVC function identifier
 * @param args Argument words, may be NULL when @p len is 0
 * @param len Number of argument words, at most 7 for a SiP SVC call
 * @param resp Buffer for the result words, may be NULL when the capacity is 0
 * @param resp_len Capacity of @p resp in words, receives the result length
 * @param timeout Time to wait for the service channel and for the result
 *
 * @retval 0 The command or call succeeded
 * @return Positive error code of the mailbox response header, or SiP SVC status of the call
 * @retval -EINVAL A command or length out of range, or a NULL buffer with a length
 * @retval -ENOMEM No memory for the command or response buffer
 * @retval -ETIMEDOUT The request got no result in time
 * @retval -EBUSY The channel was not free in time
 * @retval -EBUSY The service refused the request
 * @retval -EIO The EL3 firmware failed to forward a mailbox command or returned no response
 */
int altera_sdm_send(const struct device *dev, enum altera_sdm_call call, uint32_t cmd,
		    const uint32_t *args, size_t len, uint32_t *resp, size_t *resp_len,
		    k_timeout_t timeout);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_FIRMWARE_ALTERA_SDM_ALTERA_SDM_H_ */
