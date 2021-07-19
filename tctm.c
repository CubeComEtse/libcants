/**
 * @file tctm.c
 *
 */

/**
 * @addtogroup CAN-TS
 * @{
 */
#include <string.h>
#include "client.h"
#include "FreeRTOS.h"
#include "queue.h"
#include "task.h"
#include "tctm.h"

/* TC & TM task related buffers */
static GLOBAL_RO QueueHandle_t tc_queue = NULL;
static StaticQueue_t tc_queue_struct;
static uint8_t tc_queue_buffer[TC_QUEUE_LEN * sizeof(struct cants_msg)];

static GLOBAL_RO QueueHandle_t tm_queue = NULL;
static StaticQueue_t tm_queue_struct;
static uint8_t tm_queue_buffer[TM_QUEUE_LEN * sizeof(struct cants_msg)];

/* TC & TM queue related buffers */
static StaticTask_t tc_task_buffer;
static StackType_t tc_task_stack[TC_STACK_SIZE];

static StaticTask_t tm_task_buffer;
static StackType_t tm_task_stack[TM_STACK_SIZE];

static GLOBAL_RO TaskHandle_t tm_handle;

/** next UTM channel to send */
static GLOBAL uint8_t utm_ch;

/** keep-alive related configuration */
static GLOBAL struct cants_keepalive_cfg ka_config;

/** flag for forcing keepalive message */
static GLOBAL uint8_t force_keepalive;

/**
 * @brief Send keep-alive message
 * @retval None
 */
static void cants_send_keepalive(void)
{
	struct cants_msg msg;
	int8_t ack = 0;
	uint16_t cnt;

	if (ka_config.utm_ch_max < ka_config.utm_ch_min)
		return;

	/* destination address is predefined */
	msg.destination = CANTS_KEEPALIVE_ID;
	msg.source = CANTS_NODE_ID;
	msg.type = cants_type_unsolicited_tm;

	cnt = ka_config.utm_ch_max - ka_config.utm_ch_min + 1;

	/* read next telemetry channel to send, skip unavailable/invalid */
	while (ack <= 0 && cnt--) {
		ack = cants_telemetry_handler(msg.destination, msg.source,
									  utm_ch, &msg.length, msg.data);
		msg.command = utm_ch;
		if (++utm_ch > ka_config.utm_ch_max)
			utm_ch = ka_config.utm_ch_min;
	}

	if (ack > 0)
		cants_send_msg(&msg, 1);
}

/**
 * @brief Telemetry task. Handles telemetry requests.
 * @param [in] arg ignored
 * @retval None
 */
static TASK_FUNC void cants_tm(void *arg)
{
	TickType_t wait_time = portMAX_DELAY;
	TimeOut_t timeout;
	struct cants_msg msg;
	uint8_t channel;
	int8_t ack;

	(void)arg;

	if (ka_config.period) {
		wait_time = 0;
		vTaskSetTimeOutState(&timeout);
	}

	while (1) {
		if (xQueueReceive(tm_queue, &msg, wait_time)) {
			/* Ignore non-telemetry requests or those with data */
			if (msg.type == cants_type_telemetry && msg.length == 0) {
				channel = msg.command & 0xff;
				ack = cants_telemetry_handler(msg.source, msg.destination,
											  channel, &msg.length, msg.data);

				/*
				 * Ignore response if handler requested so with negative number.
				 * This is useful for cases where second node address is handled
				 * differently.
				 */
				if (ack >= 0)
					tctm_send_ack(&msg, ack);
			}
		}

		/* send keep-alive packet only if period time expired */
		if (ka_config.period && (xTaskCheckForTimeOut(&timeout, &wait_time) != pdFALSE || force_keepalive)) {
			force_keepalive = 0;
			cants_send_keepalive();

			/* reset timeout */
			wait_time = ka_config.period;
			vTaskSetTimeOutState(&timeout);
		}
	}
}

/**
 * @brief Telecommand task. Handles telecommand requests.
 * @param [in] arg ignored
 * @retval None
 */
static TASK_FUNC void cants_tc(void *arg)
{
	struct cants_msg msg;
	uint8_t channel;
	int8_t ack;

	(void)arg;

	while (1) {
		if (xQueueReceive(tc_queue, &msg, portMAX_DELAY)) {
			/* Ignore non-telecommand messages. At this point, there shouldn't be any. */
			if (msg.type == cants_type_telecommand) {
				channel = msg.command & 0xff;
				ack = cants_telecommand_handler(msg.source, msg.destination,
												channel, msg.length, msg.data);

				/*
				 * Ignore response if handler requested so with negative number.
				 * This is useful for cases where second node address is handled
				 * differently.
				 */
				if (ack >= 0)
					tctm_send_ack(&msg, ack);
			}
		}
	}
}

static void tctm_create_tc_task(void)
{
	TaskParameters_t tc_task = {
		cants_tc,
		"CANTSTC",
		ARRAY_SIZE(tc_task_stack),
		NULL,
		TC_PRIORITY,
		tc_task_stack,
		DEFAULT_MPU_REGIONS,
		&tc_task_buffer
	};

	tc_queue = xQueueCreateStatic(TC_QUEUE_LEN, sizeof(struct cants_msg),
				tc_queue_buffer, &tc_queue_struct);

	xTaskCreateRestrictedStatic(&tc_task, NULL);
}

static void tctm_create_tm_task(void)
{
	TaskParameters_t tm_task = {
		cants_tm,
		"CANTSTM",
		ARRAY_SIZE(tm_task_stack),
		NULL,
		TM_PRIORITY,
		tm_task_stack,
		DEFAULT_MPU_REGIONS,
		&tm_task_buffer
	};

	tm_queue = xQueueCreateStatic(TM_QUEUE_LEN, sizeof(struct cants_msg),
			tm_queue_buffer, &tm_queue_struct);

	xTaskCreateRestrictedStatic(&tm_task, &tm_handle);
}

void tctm_init(const struct cants_keepalive_cfg *cfg)
{

	ka_config = *cfg;
	utm_ch = ka_config.utm_ch_min;
	force_keepalive = 0;

	tctm_create_tc_task();
	tctm_create_tm_task();
}

uint8_t tctm_process(struct cants_msg *msg)
{
	/* send it to client handler if it's not TC/TM request */
	if ((msg->command & TCTM_RA_MASK) != TCTM_RA_REQUEST) {
		client_process_response(msg);
		return 1;
	}

	/* dispatch to correct task */
	if (msg->type == cants_type_telemetry)
		return xQueueSendToBack(tm_queue, msg, pdMS_TO_TICKS(10)) != errQUEUE_FULL;

	if (msg->type == cants_type_telecommand)
		return xQueueSendToBack(tc_queue, msg, pdMS_TO_TICKS(10)) != errQUEUE_FULL;

	return 0;
}

void tctm_send_ack(struct cants_msg *msg, uint8_t ack)
{
	/* set source and destination address */
	msg->destination = msg->source;
	msg->source = CANTS_NODE_ID;

	/* set ack or nack flag */
	msg->command &= ~TCTM_RA_MASK;
	msg->command |= ack ? TCTM_RA_ACK : TCTM_RA_NACK;

	/* set size to 0 for telecommands or nack */
	if (msg->type == cants_type_telecommand || !ack)
		msg->length = 0;

	cants_send_msg(msg, 1);
}

void cants_force_keepalive(void)
{
	if (ka_config.period) {
		force_keepalive = 1;
		xTaskAbortDelay(tm_handle);
	}
}

uint8_t cants_send_utm(uint8_t node, uint8_t channel,
					   uint8_t *data, uint8_t size,
					   uint8_t isr)
{
	struct cants_msg msg;

	if (size > 8)
		return 0;

	msg.command = channel;
	msg.destination = node;
	msg.source = CANTS_NODE_ID;
	msg.type = cants_type_unsolicited_tm;
	msg.length = size;

	memcpy(msg.data, data, size);

	return cants_send_msg(&msg, !isr);
}

/**
 * @}
 */
