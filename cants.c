/**
* @file cants.h
*
*/

/**
* @defgroup CAN-TS
* @brief CAN-TS stack
* @{
*/

#include "cants.h"

#include "FreeRTOS.h"
#include "queue.h"
#include "task.h"

#include "block.h"
#include "client.h"
#include "tctm.h"

TaskHandle_t cants_dispatcher_task_handle;

/* dispatcher queue related variables */
static GLOBAL_RO QueueHandle_t dispatcher_queue = NULL;
static StaticQueue_t dispatcher_queue_struct;
static uint8_t dispatcher_queue_buffer[DISPATCHER_QUEUE_LEN * sizeof(struct cants_msg)];

/* dispatcher task related variables */
static StaticTask_t dispatcher_task_buffer;
static StackType_t dispatcher_task_stack[DISPATCHER_STACK_SIZE];

uint8_t cants_dispatch_isr(struct cants_msg *msg)
{
    BaseType_t yield = pdFALSE;

    if (!cants_filter_msg(msg))
    return pdFALSE;

    xQueueSendToBackFromISR(dispatcher_queue, msg, &yield);

    return (uint8_t)yield;
}

uint8_t cants_dispatch(struct cants_msg *msg, uint8_t wait_time)
{
    if (!cants_filter_msg(msg))
    return 0;

    return xQueueSendToBack(dispatcher_queue, msg, wait_time) != errQUEUE_FULL;
}

/**
* @brief Dispatcher task. Dispatches messages to appropriate handlers.
* @param [in] arg ignored
* @retval None
*/
static TASK_FUNC void cants_dispatcher(void *arg)
{
    uint8_t tctm_nack, block_nack;
    struct cants_msg msg;

    (void)arg;

    while (1) {
        if (xQueueReceive(dispatcher_queue, &msg, portMAX_DELAY)) {
            tctm_nack = 0;
            block_nack = 0;

            /*
            * Dispatch messages to appropriate handlers. Only UTM and TS
            * messages are handled directly in this task.
            */
            switch (msg.type) {
                case cants_type_time_sync:
                if (msg.length)
                cants_time_sync_handler(msg.length, msg.data);
                break;
                case cants_type_unsolicited_tm:
                cants_unsolicited_handler(&msg);
                break;
                case cants_type_telecommand:
                case cants_type_telemetry:
                tctm_nack = !tctm_process(&msg);
                break;
                case cants_type_set_block:
                case cants_type_get_block:
                block_nack = !block_process(&msg);
                break;
            }

            /* if appropriate queue is full, send nack directly */
            if (tctm_nack)
            tctm_send_ack(&msg, 0);

            if (block_nack)
            block_send_ack(&msg, 0, 1);
        }
    }
}

static void cants_create_dispatch_task(void)
{
    dispatcher_queue = xQueueCreateStatic(DISPATCHER_QUEUE_LEN, sizeof(struct cants_msg), dispatcher_queue_buffer, &dispatcher_queue_struct);

    #if portUSING_MPU_WRAPPERS
    TaskParameters_t task = {
        cants_dispatcher,
        "CANTSDISP",
        ARRAY_SIZE(dispatcher_task_stack),
        NULL,
        DISPATCHER_PRIORITY,
        dispatcher_task_stack,
        DEFAULT_MPU_REGIONS,
        &dispatcher_task_buffer
    };
    xTaskCreateRestrictedStatic(&task, &cants_dispatcher_task_handle);
    #else
    cants_dispatcher_task_handle = xTaskCreateStatic(cants_dispatcher, "CANTSDISP", ARRAY_SIZE(dispatcher_task_stack), NULL, DISPATCHER_PRIORITY, dispatcher_task_stack, &dispatcher_task_buffer);
    #endif
}

void cants_init(const cants_cfg_t *cfg)
{
    /* initialize TC, TM, block transfer and client part of the stack */
    block_init();
    #if CLIENT_ENABLED
    client_init();
    #endif
    tctm_init(cfg);

    cants_create_dispatch_task();
}

cants_cfg_t * cants_get_config(void)
{
    return tctm_get_config();
}

/**
* @}
*/
