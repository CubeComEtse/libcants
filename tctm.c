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

#define _min(a, b) ((a) < (b) ? (a) : (b))

TaskHandle_t cants_tc_task_handle;
TaskHandle_t cants_tm_task_handle;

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

/** next UTM channel to send */
static GLOBAL uint8_t utm_ch;

/** keep-alive related configuration */
static GLOBAL cants_cfg_t config;

/** flag for forcing keepalive message */
static GLOBAL uint8_t force_keepalive;

/** counter of utm rate limiting */
static GLOBAL uint32_t utm_counter;

/** tells if utm rate limiting is enabled or not */
static GLOBAL_RO uint8_t utm_rate_limit;

/**
* @brief Send keep-alive message
* @retval None
*/
static void cants_send_keepalive(void)
{
    struct cants_msg msg;
    int8_t ack = 0;
    uint16_t cnt;

    if (config.utm_ch_max < config.utm_ch_min)
    return;

    /* destination address is predefined */
    msg.destination = CANTS_KEEPALIVE_ID;
    msg.source = config.node_id;
    msg.type = cants_type_unsolicited_tm;

    cnt = config.utm_ch_max - config.utm_ch_min + 1;

    /* read next telemetry channel to send, skip unavailable/invalid */
    while (ack <= 0 && cnt--) {
        ack = cants_telemetry_handler(msg.destination, msg.source, utm_ch, &msg.length, msg.data);
        msg.command = utm_ch;
        if (++utm_ch > config.utm_ch_max)
        utm_ch = config.utm_ch_min;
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
    TickType_t ka_wait_time = portMAX_DELAY;
    TickType_t utm_wait_time = portMAX_DELAY;
    TimeOut_t ka_timeout, utm_timeout;
    struct cants_msg msg;
    uint8_t channel;
    int8_t ack;

    (void)arg;

    if (config.ka_period) {
        ka_wait_time = 0;
        vTaskSetTimeOutState(&ka_timeout);
    }

    if (utm_rate_limit) {
        utm_wait_time = config.utm_period;
        vTaskSetTimeOutState(&utm_timeout);
    }

    while (1) {
        if (xQueueReceive(tm_queue, &msg, _min(ka_wait_time, utm_wait_time))) {
            /* Ignore non-telemetry requests or those with data */
            if (msg.type == cants_type_telemetry && msg.length == 0) {
                channel = msg.command & 0xff;
                ack = cants_telemetry_handler(msg.source, msg.destination, channel, &msg.length, msg.data);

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
        if (config.ka_period && (xTaskCheckForTimeOut(&ka_timeout, &ka_wait_time) != pdFALSE || force_keepalive)) {
            force_keepalive = 0;
            cants_send_keepalive();

            /* reset timeout */
            vTaskSetTimeOutState(&ka_timeout);
            ka_wait_time = config.ka_period;
        }

        if (utm_rate_limit && (xTaskCheckForTimeOut(&utm_timeout, &utm_wait_time) != pdFALSE)) {
            /* reset timeout */
            vTaskSetTimeOutState(&utm_timeout);
            utm_wait_time = config.utm_period;

            taskENTER_CRITICAL();
            utm_counter = 0;
            taskEXIT_CRITICAL();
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
                ack = cants_telecommand_handler(msg.source, msg.destination, channel, msg.length, msg.data);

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
    tc_queue = xQueueCreateStatic(TC_QUEUE_LEN, sizeof(struct cants_msg), tc_queue_buffer, &tc_queue_struct);
    
    #if portUSING_MPU_WRAPPERS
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
    xTaskCreateRestrictedStatic(&tc_task, &cants_tc_task_handle);
    #else
    cants_tc_task_handle = xTaskCreateStatic(cants_tc, "CANTSTC", ARRAY_SIZE(tc_task_stack), NULL, TC_PRIORITY, tc_task_stack, &tc_task_buffer);
    #endif
}

static void tctm_create_tm_task(void)
{
    tm_queue = xQueueCreateStatic(TM_QUEUE_LEN, sizeof(struct cants_msg), tm_queue_buffer, &tm_queue_struct);
    
    #if portUSING_MPU_WRAPPERS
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
    xTaskCreateRestrictedStatic(&tm_task, &cants_tc_task_handle);
    #else
    cants_tc_task_handle = xTaskCreateStatic(cants_tm, "CANTSTM", ARRAY_SIZE(tm_task_stack), NULL, TM_PRIORITY, tm_task_stack, &tm_task_buffer);
    #endif
}

void tctm_init(const cants_cfg_t *cfg)
{

    config = *cfg;
    utm_ch = config.utm_ch_min;
    force_keepalive = 0;
    utm_counter = 0;
    utm_rate_limit = config.utm_counter && config.utm_period;

    tctm_create_tc_task();
    tctm_create_tm_task();
}

cants_cfg_t * tctm_get_config(void)
{
    return &config;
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
    msg->source = config.node_id;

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
    if (config.ka_period) {
        force_keepalive = 1;
        xTaskAbortDelay(cants_tc_task_handle);
    }
}

uint8_t cants_send_utm(uint8_t node, uint8_t channel,
uint8_t *data, uint8_t size,
uint8_t isr)
{
    struct cants_msg msg;

    if (size > 8)
    return 0;

    if (utm_rate_limit) {
        uint8_t ok = 0;

        taskENTER_CRITICAL();
        if (utm_counter < config.utm_counter) {
            ok = 1;
            utm_counter++;
        }
        taskEXIT_CRITICAL();

        if (!ok)
        return 0;
    }

    msg.command = channel;
    msg.destination = node;
    msg.source = config.node_id;
    msg.type = cants_type_unsolicited_tm;
    msg.length = size;

    memcpy(msg.data, data, size);

    return cants_send_msg(&msg, !isr);
}

/**
* @}
*/
