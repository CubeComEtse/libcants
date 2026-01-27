/**
 * @file cants.h
 *
 */

/**
 * @addtogroup CAN-TS CAN-TS stack
 * @{
 */

#ifndef CANTS_H_
#define CANTS_H_

#include <stdint.h>

#include "cants_config.h"

/**
 * @enum cants_type
 * @brief CAN-TS transfer types
 */
enum cants_type {
	cants_type_time_sync = 0, /**< Time Sync transfer type */
	cants_type_unsolicited_tm, /**< Unsolicited Telemetry transfer type */
	cants_type_telecommand, /**< Telecommand transfer type */
	cants_type_telemetry, /**< Telemetry transfer type */
	cants_type_set_block, /**< Set Block transfer type */
	cants_type_get_block, /**< Get Block transfer type */
};
/**
 *@}
 */

/**
 * @enum cants_client_status
 * @brief CAN-TS client status types
 */
enum cants_client_status {
	cants_client_status_success = 0, /**< transfer finished successfully */
	cants_client_status_invalid, /**< invalid transfer parameters */
	cants_client_status_timeout, /**< transfer timed out */
	cants_client_status_nack, /**< remote node rejected transfer */
	cants_client_status_queue_full, /**< not enough space in queue */
};
/**
 *@}
 */

/**
 * @struct cants_msg
 * @brief CAN-TS message
 */
struct cants_msg {
	uint8_t destination; /**< CAN-TS destination ID */
	uint8_t type; /**< CAN-TS frame type */
	uint8_t source; /**< CAN-TS source ID */
	uint16_t command; /**< CAN-TS command */
	uint8_t length; /**< length of data array */
	uint8_t data[8]; /**< data in CAN-TS message */
};
/**
 *@}
 */

/**
 * @struct cants_keepalive_cfg
 * @brief CAN-TS keep-alive transmission configuration
 */
typedef struct cants_cfg_s {
    uint8_t node_id; /**< address of this node */
	uint8_t utm_ch_min; /**< minimum telemetry channel */
	uint8_t utm_ch_max; /**< maximum telemetry channel */
	uint16_t ka_period; /**< transmission period */
	uint32_t utm_period; /**< period in ms for UTM rate limiting */
	uint32_t utm_counter; /**< maximum allowed number of UTM messages inside UTM period */
} cants_cfg_t;
/**
 *@}
 */

struct cants_request {
	uint8_t destination;
	uint8_t source;
	uint8_t type;
	union {
		struct {
			uint8_t channel;
			uint8_t size;
			uint8_t data[8];
		} tctm;
		struct {
			uint8_t addr_len;
			uint8_t addr[8];
			uint16_t size;
			uint8_t *buffer;
		} block;
	} u;

	void (*finished_cb)(struct cants_request *req, uint8_t status);
	void *finished_cb_data; /**< can be set to anything, ignored by stack */
};

/**
 * @brief Initialize CAN-TS stack
 * @param [in] cfg keep-alive transmission configuration
 * @retval None
 */
void cants_init(const cants_cfg_t *cfg);

/**
 * @brief Get internal config
 * @retval pointer to internal config struct instance
 */
cants_cfg_t * cants_get_config(void);

/**
 * @brief Put CAN-TS message in processing queue from ISR
 * @param [in] msg CAN-TS message to process
 * @retval 1 if message is queued for processing, 0 otherwise
 */
uint8_t cants_dispatch_isr(struct cants_msg *msg);

/**
 * @brief Put CAN-TS message in processing queue
 * @param [in] msg CAN-TS message to process
 * @param [in] wait_time Maximum time in ms to wait on free slot in queue
 * @retval 1 if message is queued for processing, 0 otherwise
 */
uint8_t cants_dispatch(struct cants_msg *msg, uint8_t wait_time);

/* utility functions */

/**
 * @brief Parse CAN ID field to CAN-TS fields
 * @param [out] out CAN-TS structure which gets populated with parsed value
 * @param [in] id CAN ID to parse
 * @retval None
 */
void cants_parse_id(struct cants_msg *out, uint32_t id);

/**
 * @brief Converts CAN-TS message fields to CAN ID
 * @param [in] in CAN-TS message
 * @retval constructed CAN ID
 */
uint32_t cants_construct_id(struct cants_msg *in);

/**
 * @brief Immediately send keep alive message
 * @retval None
 */
void cants_force_keepalive(void);

/**
 * @brief Send unsolicited TM message
 * @param [in] node Destination node ID
 * @param [in] channel UTM channel number
 * @param [in] data UTM data
 * @param [in] size Size of UTM data, max. 8 bytes
 * @param [in] isr Tells if function is called from ISR (non-null) or not (0)
 * @retval non-zero if UTM message was queued for sending successfully, 0 otherwise
 */
uint8_t cants_send_utm(uint8_t node, uint8_t channel,
					   uint8_t *data, uint8_t size,
					   uint8_t isr);

#if CLIENT_ENABLED
/**
 * @brief Execute client communication with remote node
 * @param [in] request Request to process
 * @param [in] wait_time time to wait in ms in case of client request queue is full
 * @retval None. All errors are reported through callback.
 */
void cants_client_request(struct cants_request *request, uint16_t wait_time);

/**
 * @brief Execute client communication with remote node from ISR
 * @param [in] request Request to process
 * @retval 0 if there is no need to yield, any other value, ISR should yield.
 *         All errors are reported through callback.
 */
uint8_t cants_client_request_from_isr(struct cants_request *request);

/**
 * @brief Execute client communication with remote node. It's guaranteed to be queued
 *        in the front of the queue and it might drop oldest request if queue is full.
 * @param [in] request Request to process
 * @retval None
 */
void cants_client_priority_request(struct cants_request *request);
#endif

/* these functions must be provided by FW */

/**
 * @brief Filter incoming CAN-TS messages. End system specific implementation must be provided.
 * @param [in] msg CAN-TS message to receive
 * @retval non-zero if message is should be processed further, 0 otherwise
 */
uint8_t cants_filter_msg(struct cants_msg *msg);

/**
 * @brief Send CAN-TS message. End system specific implementation must be provided.
 * @param [in] msg CAN-TS message to send
 * @param [in] wait_allowed 0 if blocking is not allowed, any other value means allowed
 * @retval 0 if message was not send successfully, any other value means success
 */
uint8_t cants_send_msg(struct cants_msg *msg, uint8_t wait_allowed);

/**
 * @brief Time Sync handler. End system specific implementation must be provided.
 * @param [in] length length of data array
 * @param [in] data Time Sync data
 * @retval None
 */
void cants_time_sync_handler(uint8_t length, uint8_t *data);

/**
 * @brief Unsolicited Telemetry handler. End system specific implementation must be provided.
 * @param [in] msg CAN-TS message with unsolicited telemetry
 * @retval None
 */
void cants_unsolicited_handler(const struct cants_msg *msg);

/**
 * @brief Telecommand handler. End system specific implementation must be provided.
 * @param [in] src Source node ID
 * @param [in] dst Destination node ID
 * @param [in] channel Telecommand channel
 * @param [in] length Length of telecommand data
 * @param [in] data Telecommand data
 * @retval positive value if telemetry was processed successfully, negative to ignore it and 0 to reject it
 */
int8_t cants_telecommand_handler(uint8_t src, uint8_t dst, uint8_t channel, uint8_t length, uint8_t *data);

/**
 * @brief Telemetry handler. End system specific implementation must be provided.
 * @param [in] src Source node ID
 * @param [in] dst Destination node ID
 * @param [in] channel Telemetry channel
 * @param [in] length Length of telemetry data
 * @param [out] data Telemetry data
 * @retval positive value if telemetry was processed successfully, negative to ignore it and 0 to reject it
 */
int8_t cants_telemetry_handler(uint8_t src, uint8_t dst, uint8_t channel, uint8_t *length, uint8_t *data);

/**
 * @brief Set Block address validation function. End system specific implementation must be provided.
 * @param [in] src Source node ID
 * @param [in] dst Destination node ID
 * @param [in] address Set Block destination address
 * @param [in] size Amount of data to write at specified address
 * @retval non-zero value if address is valid, 0 otherwise
 */
uint8_t cants_validate_write_address(uint8_t src, uint8_t dst, ADDRESS_TYPE address, uint16_t size);

/**
 * @brief Set Block handler. End system specific implementation must be provided.
 * @param [in] src Source node ID
 * @param [in] dst Destination node ID
 * @param [in] address Set Block destination address
 * @param [in] buffer Buffer, which holds data to write
 * @param [in] size Size of the buffer
 * @param [in,out] success Address of success flag, which must be set to non-zero value when data processing has succeeded.
 * @param [out] finished Address of finished flag, which must be set to non-zero value when data processing has been finished.
 * @param [in] cookie \p success and \p finished should be set only if \p success contain same value as \p cookie.
 * @retval non-zero value if data processing has started successfully, 0 otherwise
 */
uint8_t cants_write_block_handler(uint8_t src, uint8_t dst, ADDRESS_TYPE address, uint8_t *buffer, uint16_t size, uint8_t *success, uint8_t *finished, uint8_t cookie);

/**
 * @brief Read Block handler. End system specific implementation must be provided.
 * @param [in] src Source node ID
 * @param [in] dst Destination node ID
 * @param [in] address Set Block source address
 * @param [out] buffer Buffer into which data is read
 * @param [out] size Size of the request data
 * @retval non-zero if data was read into buffer, 0 otherwise
 */
uint8_t cants_read_block_handler(uint8_t src, uint8_t dst, ADDRESS_TYPE address, uint8_t *buffer, uint16_t size);

#endif

/**
 * @}
 */
