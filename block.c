/**
* @file block.c
*
*/

/**
* @addtogroup CAN-TS
* @{
*/

#include <string.h>

#include "bitmap.h"
#include "block.h"
#include "client.h"
#include "FreeRTOS.h"
#include "queue.h"
#include "task.h"

/**
* @enum sb_state
* @brief Set Block states
*/
enum sb_state {
    sb_state_idle = 0, /**< Idle state, new request is possible */
    sb_state_receiving, /**< Data packets are being received */
    sb_state_writing, /**< Buffer is being write to destination */
    sb_state_done, /**< Set Block transfer is finished */
};
/**
*@}
*/

/**
* @enum gb_state
* @brief Get Block states
*/
enum gb_state {
    gb_state_idle = 0, /**< Idle state, new request is possible */
    gb_state_wait_on_start, /**< Session open, waiting on start packet */
    gb_state_transmitting, /**< Transmitting state */
};
/**
*@}
*/

/**
* @struct sb_session
* @brief Holds state of one Set Block session
*/
struct sb_session {
    uint8_t buffer[512]; /**< intermediate buffer to hold data during trasmission */
    uint8_t bitmap[8]; /**< bitmap, represents which packet has been received */
    ADDRESS_TYPE address; /**< destination address */
    TimeOut_t timeout_state; /**< time of last valid received packet */
    TickType_t timeout; /**< remaining time before session expires */
    uint8_t source; /**< node ID of initiator of this Set Block session */
    uint8_t destination; /**< node ID of destination of this Set Block session */
    uint8_t state; /**< current state of this session, one of ::sb_state */
    uint8_t max_seq; /**< Maximum sequence number in this session */
    uint8_t last_blk_size; /**< Size of last block */
    uint8_t success; /**< Marks if operation has succeeded */
    uint8_t finished; /**< Marks if data has been written */
    uint8_t cookie; /**< Cookie for disambiguation of different sessions */
};
/**
*@}
*/

/**
* @struct gb_session
* @brief Holds state of one Get Block session
*/
struct gb_session {
    uint8_t buffer[512]; /**< intermediate buffer to hold data during trasmission */
    uint8_t bitmap[8]; /**<  bitmap, represents which packet to send */
    TimeOut_t timeout_state; /**< time of last valid received packet */
    TickType_t timeout; /**< remaining time before session expires or when to send new data burst */
    uint8_t source; /**< node ID of initiator of this Get Block session */
    uint8_t destination; /**< node ID of destination of this Get Block session */
    uint8_t state; /**< current state of this session, one of ::gb_state */
    uint8_t max_seq; /**< Maximum sequence number in this session */
    uint8_t cur_seq; /**< Sequence number of next block sent */
    ADDRESS_TYPE address; /**< block address */
};
/**
*@}
*/

/* Task handles - these are deliberately not made static such that the application could extern these to be able to suspend them if needed */
TaskHandle_t cants_setblock_task_handle;
TaskHandle_t cants_getblock_task_handle;

/* Set & Get block queue related buffers */
static GLOBAL_RO QueueHandle_t setblock_queue = NULL;
static StaticQueue_t setblock_queue_struct;
static uint8_t setblock_queue_buffer[SETBLOCK_QUEUE_LEN * sizeof(struct cants_msg)];

static GLOBAL_RO QueueHandle_t getblock_queue = NULL;
static StaticQueue_t getblock_queue_struct;
static uint8_t getblock_queue_buffer[GETBLOCK_QUEUE_LEN * sizeof(struct cants_msg)];

/* Set & Get block task related buffers */
static StaticTask_t getblock_task_buffer;
static StackType_t getblock_task_stack[GETBLOCK_STACK_SIZE];

static StaticTask_t setblock_task_buffer;
static StackType_t setblock_task_stack[SETBLOCK_STACK_SIZE];

/* globals which hold session states */
static GLOBAL struct sb_session sb_sessions[MAX_SB_SESSIONS];
static GLOBAL struct gb_session gb_sessions[MAX_GB_SESSIONS];

/**
* @brief Validates received address and copy it into session state
* @param [in] msg Received CAN-TS frame
* @param [out] address destination variable, to which address will be copied into
* @retval 0 on failure, 1 on success
*/
static uint8_t block_copy_address(struct cants_msg *msg, ADDRESS_TYPE *address)
{
    uint8_t len = msg->length;

    /* trim trailing zeros */
    while (len > 1 && !msg->data[len - 1])
    --len;

    if (len == 0 || len > sizeof(*address))
    return 0;

    *address = 0;
    memcpy(address, msg->data, len);

    return 1;
}

/**
* @brief Find Set Block session state based on source ID
* @param [in] msg CAN-TS message
* @retval pointer to a session state if existing session is found, NULL otherwise
*/
static struct sb_session *block_get_sb_session(struct cants_msg *msg)
{
    uint8_t i;

    for (i = 0; i < MAX_SB_SESSIONS; ++i) {
        struct sb_session *session = &sb_sessions[i];

        /* match session based on source ID */
        if (session->source == msg->source &&
        session->destination == msg->destination &&
        session->state != sb_state_idle)
        return session;
    }

    return NULL;
}

/**
* @brief Find free slot for new Set Block session
* @retval pointer to a new session state if available, NULL otherwise
*/
static struct sb_session *block_new_sb_session(void)
{
    uint8_t i;

    for (i = 0; i < MAX_SB_SESSIONS; ++i) {
        struct sb_session *session = &sb_sessions[i];

        if (session->state == sb_state_idle)
        return session;
    }

    return NULL;
}

/**
* @brief Sets new timeout for Set Block session, based on state
* @param [in] session session state
* @retval None
*/
static void block_sb_reset_timeout(struct sb_session *session)
{
    vTaskSetTimeOutState(&session->timeout_state);
    /* when writing data, value of "done" field has to be checked more often */
    session->timeout = (session->state == sb_state_writing) ?
    pdMS_TO_TICKS(SB_WRITING_INTERVAL) : pdMS_TO_TICKS(SB_TIMEOUT);
}

/**
* @brief Handle Set Block timeouts
* @param [in] session session state
* @retval None
*/
static void block_sb_timeout(struct sb_session *session)
{
    if (session->state == sb_state_writing) {
        if (session->finished)
        session->state = sb_state_done;
        block_sb_reset_timeout(session);
        } else {
        session->state = sb_state_idle;
    }
}

/**
* @brief Set Block handling task
* @param [in] arg ignored
* @retval None
*/
static TASK_FUNC void cants_setblock_task(void *arg)
{
    TickType_t timeout = portMAX_DELAY;
    struct sb_session *session;
    uint8_t seq, i, nack, ra;
    ADDRESS_TYPE address;
    struct cants_msg msg;
    int8_t tindex = -1;

    (void)arg;

    while (1) {
        if (xQueueReceive(setblock_queue, &msg, timeout)) {
            ra = msg.command >> BLOCK_RA_SHIFT;

            /* find session state coresponding to message source id */
            session = block_get_sb_session(&msg);
            nack = 1;

            switch (ra) {
                /* process request message */
                case BLOCK_RA_REQUEST:
                seq = msg.command & 0x3f;
                if (!session) {
                    session = block_new_sb_session();
                    /* validate session request */
                    nack = !session ||
                    !block_copy_address(&msg, &session->address) ||
                    !cants_validate_write_address(msg.source, msg.destination,
                    session->address,
                    (uint16_t)(seq + 1) * 8);
                    if (!nack) {
                        /* initialize session state */
                        session->source = msg.source;
                        session->destination = msg.destination;
                        session->max_seq = seq;
                        session->cookie++;
                        memset(session->bitmap, 0, sizeof(session->bitmap));
                        session->state = sb_state_receiving;
                        block_send_ack(&msg, 1, 1);
                    }
                    } else {
                    nack = !block_copy_address(&msg, &address) ||
                    session->address != address ||
                    session->max_seq != seq;
                    if (!nack)
                    block_send_ack(&msg, 1, 1);
                }
                break;
                /* process abort message */
                case BLOCK_RA_ABORT:
                if (msg.length == 0) {
                    nack = 0;
                    if (session) {
                        session->state = sb_state_idle;
                        session = NULL;
                    }
                    block_send_ack(&msg, 1, 1);
                }
                break;
                /* process status message */
                case BLOCK_RA_SB_STATUS:
                if (session && msg.length == 0) {
                    nack = 0;
                    msg.destination = msg.source;
                    msg.source = session->destination;
                    msg.command = BLOCK_RA_SB_REPORT << BLOCK_RA_SHIFT;
                    if (session->state >= sb_state_writing &&
                    session->finished && session->success)
                    msg.command |= 1U << BLOCK_RA_SB_DONE;
                    msg.length = (session->max_seq + 1 + 7) / 8;
                    memcpy(msg.data, session->bitmap, msg.length);
                    cants_send_msg(&msg, 1);
                }
                break;
                /* process transfer message */
                case BLOCK_RA_SB_TRANSFER:
                if (session && session->state == sb_state_receiving) {
                    seq = msg.command & 0x3f;

                    /* validate sequence number and message length */
                    if ((seq < session->max_seq && msg.length == 8) ||
                    (seq == session->max_seq && msg.length > 0)) {
                        nack = 0;

                        /* last block may be of different length */
                        if (seq == session->max_seq)
                        session->last_blk_size = msg.length;

                        /* mark block as received and copy it's data */
                        bitmap_set_bit(session->bitmap, seq);
                        memcpy(&session->buffer[(uint16_t)seq * 8], msg.data, msg.length);

                        /* if all data transfer has been received, start processing the data */
                        if (bitmap_check_full(session->bitmap, session->max_seq + 1)) {
                            uint16_t size = session->max_seq * 8 + session->last_blk_size;

                            session->success = session->cookie;
                            session->finished = 0;
                            session->state = sb_state_writing;

                            cants_write_block_handler(msg.source, msg.destination,
                            session->address, session->buffer,
                            size, &session->success,
                            &session->finished, session->cookie);
                        }
                    }
                }
                break;
                default:
                /* nothing to do */
                break;
            }
            if (nack)
            block_send_ack(&msg, 0, 1);
            else if (session)
            /* all valid packets reset timeout */
            block_sb_reset_timeout(session);
            } else if (tindex > -1) {
            /* process timeout */
            cants_assert(tindex < MAX_SB_SESSIONS);
            block_sb_timeout(&sb_sessions[tindex]);
        }

        /* search for the next timeout */
        timeout = portMAX_DELAY;
        tindex = -1;
        for (i = 0; i < MAX_SB_SESSIONS; i++) {
            session = &sb_sessions[i];

            /* skip inactive sessions */
            if (session->state == sb_state_idle)
            continue;

            /* immediately handle expired timeouts */
            if (xTaskCheckForTimeOut(&session->timeout_state, &session->timeout) != pdFALSE)
            block_sb_timeout(session);

            /* above "if" changed either state or timeout, so state have to be checked again */
            if (session->state != sb_state_idle && session->timeout < timeout) {
                /* store info about next timeout */
                timeout = session->timeout;
                tindex = i;
            }
        }
    }
}

/**
* @brief Find Get Block session state based on source ID
* @param [in] msg CAN-TS message
* @retval pointer to a session state if existing session is found, NULL otherwise
*/
static struct gb_session *block_get_gb_session(struct cants_msg *msg)
{
    uint8_t i;

    for (i = 0; i < MAX_GB_SESSIONS; ++i) {
        struct gb_session *session = &gb_sessions[i];

        /* match session based on source ID */
        if (session->source == msg->source &&
        session->destination == msg->destination &&
        session->state != gb_state_idle)
        return session;
    }

    return NULL;
}

/**
* @brief Find free slot for new Get Block session
* @retval pointer to a new session state if available, NULL otherwise
*/
static struct gb_session *block_new_gb_session(void)
{
    uint8_t i;

    for (i = 0; i < MAX_GB_SESSIONS; ++i) {
        struct gb_session *session = &gb_sessions[i];

        if (session->state == gb_state_idle)
        return session;
    }

    return NULL;
}

/**
* @brief Sets new timeout for Get Block session, based on state
* @param [in] session session state
* @retval None
*/
static void block_gb_reset_timeout(struct gb_session *session)
{
    vTaskSetTimeOutState(&session->timeout_state);
    session->timeout = (session->state == gb_state_transmitting) ?
    pdMS_TO_TICKS(GB_BURST_INTERVAL) : pdMS_TO_TICKS(GB_TIMEOUT);
}

/**
* @brief Sends burst of data frames
* @param [in] session session state
* @retval None
*/
static void block_gb_burst(struct gb_session *session)
{
    struct cants_msg msg;
    uint8_t cnt = 0;

    /* prepare static fields for messages */
    msg.destination = session->source;
    msg.source = session->destination;
    msg.length = 8;
    msg.type = cants_type_get_block;

    /* Send burst of data frames. It will send GB_BURST_SIZE packets at most. */
    while (session->cur_seq <= session->max_seq && cnt < GB_BURST_SIZE) {
        if (bitmap_get_bit(session->bitmap, session->cur_seq)) {
            /* set sequence number and copy data */
            msg.command = (BLOCK_RA_GB_TRANSFER << BLOCK_RA_SHIFT) | session->cur_seq;
            memcpy(msg.data, &session->buffer[(uint16_t)(session->cur_seq) * 8], 8);
            if (!cants_send_msg(&msg, 0))
            return;
            cnt++;
        }
        session->cur_seq++;
    }

    if (session->cur_seq > session->max_seq)
    session->state = gb_state_wait_on_start;
}

/**
* @brief Handle Get Block timeouts
* @param [in] session session state
* @retval None
*/
static void block_gb_timeout(struct gb_session *session)
{
    if (session->state == gb_state_transmitting) {
        block_gb_burst(session);
        block_gb_reset_timeout(session);
        } else {
        session->state = gb_state_idle;
    }
}

/**
* @brief Get Block handling task
* @param [in] arg ignored
* @retval None
*/
static TASK_FUNC void cants_getblock_task(void *arg)
{
    TickType_t timeout = portMAX_DELAY;
    struct gb_session *session;
    uint8_t seq, nack, i, ra;
    ADDRESS_TYPE address;
    struct cants_msg msg;
    int8_t tindex = -1;

    (void)arg;

    while (1) {
        if (xQueueReceive(getblock_queue, &msg, timeout)) {
            ra = msg.command >> BLOCK_RA_SHIFT;

            /* find session state coresponding to message source id */
            session = block_get_gb_session(&msg);
            nack = 1;

            switch (ra) {
                /* process request */
                case BLOCK_RA_REQUEST:
                seq = msg.command & 0x3f;
                if (!session) {
                    session = block_new_gb_session();
                    /* validate session request */
                    nack = !session ||
                    !block_copy_address(&msg, &session->address) ||
                    !cants_read_block_handler(
                    msg.source, msg.destination,
                    session->address, session->buffer,
                    (uint16_t)(seq + 1) * 8);
                    if (!nack) {
                        /* initialize session state */
                        session->source = msg.source;
                        session->destination = msg.destination;
                        session->max_seq = seq;
                        session->state = gb_state_wait_on_start;
                        block_send_ack(&msg, 1, 1);
                    }
                    } else {
                    nack = !block_copy_address(&msg, &address) ||
                    session->address != address ||
                    session->max_seq != seq;
                    if (!nack)
                    block_send_ack(&msg, 1, 1);
                }
                break;
                /* process abort message */
                case BLOCK_RA_ABORT:
                if (msg.length == 0) {
                    nack = 0;
                    if (session) {
                        session->state = gb_state_idle;
                        session = NULL;
                    }
                    block_send_ack(&msg, 1, 1);
                }
                break;
                /* process start message */
                case BLOCK_RA_GB_START:
                if (session && bitmap_validate(msg.data, msg.length,
                session->max_seq + 1)) {
                    nack = 0;
                    memcpy(&session->bitmap, msg.data, msg.length);
                    session->cur_seq = 0;
                    session->state = gb_state_transmitting;
                    block_gb_burst(session);
                }
                break;
                default:
                /* nothing to do */
                break;
            }
            if (nack)
            block_send_ack(&msg, 0, 1);
            else if (session)
            /* all valid packets reset timeout */
            block_gb_reset_timeout(session);
            } else if (tindex > -1) {
            /* process timeout */
            cants_assert(tindex < MAX_GB_SESSIONS);
            block_gb_timeout(&gb_sessions[tindex]);
            tindex = -1;
        }

        /* search for the next timeout */
        timeout = portMAX_DELAY;
        tindex = -1;
        for (i = 0; i < MAX_GB_SESSIONS; i++) {
            session = &gb_sessions[i];

            /* skip inactive sessions */
            if (session->state == gb_state_idle)
            continue;

            /* immediately handle expired timeouts */
            if (xTaskCheckForTimeOut(&session->timeout_state, &session->timeout) != pdFALSE)
            block_gb_timeout(session);

            /* above "if" changed either state or timeout, so state have to be checked again */
            if (session->state != gb_state_idle && session->timeout < timeout) {
                /* store info about next timeout */
                timeout = session->timeout;
                tindex = i;
            }
        }
    }
}

static void block_create_gb_task(void)
{

    getblock_queue = xQueueCreateStatic(GETBLOCK_QUEUE_LEN, sizeof(struct cants_msg), getblock_queue_buffer, &getblock_queue_struct);

    #if portUSING_MPU_WRAPPERS
    TaskParameters_t gb_task = {
        cants_getblock_task,
        "CANTSGB",
        ARRAY_SIZE(getblock_task_stack),
        NULL,
        GETBLOCK_PRIORITY,
        getblock_task_stack,
        DEFAULT_MPU_REGIONS,
        &getblock_task_buffer
    };
    xTaskCreateRestrictedStatic(&gb_task, &cants_getblock_task_handle);
    #else
    cants_getblock_task_handle = xTaskCreateStatic(cants_getblock_task, "CANTSGB", ARRAY_SIZE(getblock_task_stack), NULL, GETBLOCK_PRIORITY, getblock_task_stack, &getblock_task_buffer);
    #endif
}

static void block_create_sb_task(void)
{
    setblock_queue = xQueueCreateStatic(SETBLOCK_QUEUE_LEN, sizeof(struct cants_msg), setblock_queue_buffer, &setblock_queue_struct);

    #if portUSING_MPU_WRAPPERS
    TaskParameters_t sb_task = {
        cants_setblock_task,
        "CANTSSB",
        ARRAY_SIZE(setblock_task_stack),
        NULL,
        SETBLOCK_PRIORITY,
        setblock_task_stack,
        DEFAULT_MPU_REGIONS,
        &setblock_task_buffer
    };
    xTaskCreateRestrictedStatic(&sb_task, &cants_setblock_task_handle);
    #else
    cants_setblock_task_handle = xTaskCreateStatic(cants_setblock_task, "CANTSSB", ARRAY_SIZE(setblock_task_stack), NULL, SETBLOCK_PRIORITY, setblock_task_stack, &setblock_task_buffer);
    #endif
}

void block_init(void)
{
    block_create_gb_task();
    block_create_sb_task();
}

uint8_t block_process(struct cants_msg *msg)
{
    uint8_t ra;

    ra = msg->command >> BLOCK_RA_SHIFT;

    /* dispatch message to appropriate task */
    if (msg->type == cants_type_set_block) {
        if (ra == BLOCK_RA_ACK || ra == BLOCK_RA_NACK || ra == BLOCK_RA_SB_REPORT) {
            client_process_response(msg);
            return 1;
            } else {
            return xQueueSendToBack(setblock_queue, msg, pdMS_TO_TICKS(10)) != errQUEUE_FULL;
        }
    }

    if (msg->type == cants_type_get_block) {
        if (ra == BLOCK_RA_ACK || ra == BLOCK_RA_NACK || ra == BLOCK_RA_GB_TRANSFER) {
            client_process_response(msg);
            return 1;
            } else {
            return xQueueSendToBack(getblock_queue, msg, pdMS_TO_TICKS(10)) != errQUEUE_FULL;
        }
    }

    return 0;
}

void block_send_ack(struct cants_msg *msg, uint8_t ack, uint8_t wait_allowed)
{
    uint8_t dst_id;

    /* set source and destination address */
    dst_id = msg->destination;
    msg->destination = msg->source;
    msg->source = dst_id;

    /* set ack or nack flag */
    if (ack) {
        msg->command &= ~(7 << BLOCK_RA_SHIFT);
        msg->command |= BLOCK_RA_ACK << BLOCK_RA_SHIFT;
        } else {
        msg->command = BLOCK_RA_NACK << BLOCK_RA_SHIFT;
        /* nack frame hasn't any data */
        msg->length = 0;
    }

    cants_send_msg(msg, wait_allowed);
}

/**
* @}
*/
