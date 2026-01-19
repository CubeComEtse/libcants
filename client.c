/* Copyright (c) 2019 SkyLabs d.o.o. <info@skylabs.si> */
#include <string.h>
#include "bitmap.h"
#include "block.h"
#include "client.h"
#include "FreeRTOS.h"
#include "queue.h"
#include "task.h"
#include "tctm.h"

#define GET_DONE_BIT(value) ((value) & (1 << 6))

#define BLOCK_STATE_REQUEST 0
#define BLOCK_STATE_DATA    1
#define BLOCK_STATE_ABORT   2
#define BLOCK_STATE_REPORT  3

#define BLOCK_TYPE_GET 0
#define BLOCK_TYPE_SET 1

#define FILTER_TYPE_BLOCK 0
#define FILTER_TYPE_TC    1
#define FILTER_TYPE_TM    2

struct block_state {
    uint8_t state;
    uint8_t blk_count;
    struct cants_request *req;
};

TaskHandle_t cants_client_task_handle;

static GLOBAL_RO QueueHandle_t request_queue = NULL;
static StaticQueue_t request_queue_struct;
static uint8_t request_queue_buffer[REQUEST_QUEUE_LEN * sizeof(struct cants_request)];

static GLOBAL_RO QueueHandle_t response_queue = NULL;
static StaticQueue_t response_queue_struct;
static uint8_t response_queue_buffer[RESPONSE_QUEUE_LEN * sizeof(struct cants_msg)];

static StaticTask_t cli_task_buffer;
static StackType_t cli_task_stack[CLIENT_STACK_SIZE];

static uint8_t client_compare_addresses(uint8_t len1, uint8_t *addr1, uint8_t len2, uint8_t *addr2)
{
    if (len1 > 8 || len2 > 8)
    return 0;

    /* Trim trailing zeros.
    *
    * Zero address should not be trimmed completely.
    * If address 0 is given, leave last byte un-trimmed.
    *
    * */
    while (len1>1 && !addr1[len1 - 1])
    --len1;

    while (len2>1 && !addr2[len2 - 1])
    --len2;

    /* lengths must match and must be at least 1 byte */
    if (!len1 || !len2 || len1 != len2)
    return 0;

    return !memcmp(addr1, addr2, len1);
}

static uint8_t client_filter_block(struct cants_msg *msg, void *data)
{
    struct block_state *state = data;

    switch (state->state) {
        case BLOCK_STATE_REQUEST:
        /* check for ack */
        if (msg->command == ((state->blk_count - 1) | (BLOCK_RA_ACK << BLOCK_RA_SHIFT)) &&
        client_compare_addresses(msg->length, msg->data, state->req->u.block.addr_len, state->req->u.block.addr))
        return 1;

        /* check for nack */
        if (msg->command == (BLOCK_RA_NACK << BLOCK_RA_SHIFT) && msg->length == 0)
        return 1;
        break;
        case BLOCK_STATE_DATA:
        return (msg->command >> BLOCK_RA_SHIFT) == BLOCK_RA_GB_TRANSFER &&
        (msg->command & 0x7f) < state->blk_count && msg->length == 8;
        case BLOCK_STATE_ABORT:
        return msg->command == (BLOCK_RA_ACK << BLOCK_RA_SHIFT) && msg->length == 0;
        case BLOCK_STATE_REPORT:
        return (msg->command >> BLOCK_RA_SHIFT) == BLOCK_RA_SB_REPORT &&
        msg->length >= ((state->blk_count + 7) / 8) &&
        bitmap_validate(msg->data, msg->length, state->blk_count);
    }

    return 0;
}

static uint8_t client_filter_tc(struct cants_msg *msg, void *state)
{
    uint8_t *channel = state;

    return (msg->command & 0xff) == *channel &&
    msg->length == 0 &&
    ((msg->command & TCTM_RA_MASK) == TCTM_RA_ACK ||
    (msg->command & TCTM_RA_MASK) == TCTM_RA_NACK);
}

static uint8_t client_filter_tm(struct cants_msg *msg, void *state)
{
    uint8_t *channel = state;

    if ((msg->command & 0xff) == *channel) {
        if ((msg->command & TCTM_RA_MASK) == TCTM_RA_ACK && msg->length > 0)
        return 1;
        if ((msg->command & TCTM_RA_MASK) == TCTM_RA_NACK && msg->length == 0)
        return 1;
    }

    return 0;
}

static uint8_t client_wait_response(struct cants_msg *request,
struct cants_msg *response,
uint8_t filter_type,
void *state)
{
    TickType_t wait_time = CLIENT_RESPONSE_TIMEOUT;
    TimeOut_t timeout;

    vTaskSetTimeOutState(&timeout);

    while (xTaskCheckForTimeOut(&timeout, &wait_time) == pdFALSE)
    if (xQueueReceive(response_queue, response, wait_time) == pdPASS)
    if (response->destination == request->source &&
    response->source == request->destination &&
    response->type == request->type) {
        uint8_t ret = 0;

        switch (filter_type) {
            case FILTER_TYPE_BLOCK:
            ret = client_filter_block(response, state);
            break;
            case FILTER_TYPE_TC:
            ret = client_filter_tc(response, state);
            break;
            case FILTER_TYPE_TM:
            ret = client_filter_tm(response, state);
            break;
        }

        if (ret)
        return 1;
    }

    return 0;
}

static uint8_t client_retry_request(struct cants_msg *request,
struct cants_msg *response,
uint8_t filter_type,
void *state)
{
    uint8_t tries;

    for (tries = CLIENT_TRIES; tries; tries--) {
        if (!cants_send_msg(request, 1))
        continue;
        if (client_wait_response(request, response, filter_type, state))
        return 1;
    }

    return 0;
}

static uint8_t client_telecommand(struct cants_request *req, struct cants_msg *msg)
{
    struct cants_msg response;

    msg->command = req->u.tctm.channel | TCTM_RA_REQUEST;
    msg->length = req->u.tctm.size;
    memcpy(msg->data, req->u.tctm.data, 8);

    if (!client_retry_request(msg, &response, FILTER_TYPE_TC, &req->u.tctm.channel))
    return cants_client_status_timeout;

    req->u.tctm.size = 0;

    return (response.command & TCTM_RA_MASK) == TCTM_RA_ACK ?
    cants_client_status_success : cants_client_status_nack;
}

static uint8_t client_telemetry(struct cants_request *req, struct cants_msg *msg)
{
    struct cants_msg response;

    msg->command = req->u.tctm.channel | TCTM_RA_REQUEST;
    msg->length = 0;

    if (!client_retry_request(msg, &response, FILTER_TYPE_TM, &req->u.tctm.channel))
    return cants_client_status_timeout;

    if ((response.command & TCTM_RA_MASK) == TCTM_RA_ACK) {
        req->u.tctm.size = response.length;
        memcpy(req->u.tctm.data, response.data, 8);

        return cants_client_status_success;
    }

    return cants_client_status_nack;
}

static uint8_t client_sb_handler(struct cants_msg *msg, struct block_state *state)
{
    uint8_t max_seq, seq, bitmap[8] = {0}, last_len, *buffer, burst;
    uint8_t finished, send_tries, tries;
    struct cants_msg response;

    buffer = state->req->u.block.buffer;
    max_seq = state->blk_count - 1;
    /* last chunk might be shorter than 8 bytes */
    last_len = state->req->u.block.size - max_seq * 8;

    /* only reports will be received in this handler */
    state->state = BLOCK_STATE_REPORT;

    for (tries = CLIENT_TRIES, finished = 0; tries && !finished; tries--) {
        /* send all missing chunks */
        seq = 0;
        burst = 0;
        send_tries = 0;
        while (seq <= max_seq)
        if (!bitmap_get_bit(bitmap, seq)) {
            /* prepare transfer packet */
            msg->command = seq | (BLOCK_RA_SB_TRANSFER << BLOCK_RA_SHIFT);
            msg->length = seq == max_seq ? last_len : 8;
            memcpy(msg->data, &buffer[(uint16_t)seq * 8], msg->length);

            /* try to send a packet */
            if (!cants_send_msg(msg, 0)) {
                /* if it can't be send, take a pause */
                burst = GB_BURST_SIZE;
                /* unless maximum number of retries has been reached */
                if (++send_tries == CLIENT_TRIES)
                return cants_client_status_timeout;
                } else {
                seq++;
                burst++;
                send_tries = 0;
            }

            /* after every burst, take a pause, so output queue is not stalled */
            if (burst == GB_BURST_SIZE) {
                burst = 0;
                vTaskDelay(GB_BURST_INTERVAL);
            }
            } else {
            seq++;
        }

        /* prepare message for "set block report" packet */
        msg->command = BLOCK_RA_SB_STATUS << BLOCK_RA_SHIFT;
        msg->length = 0;

        if (!client_retry_request(msg, &response, FILTER_TYPE_BLOCK, state))
        return cants_client_status_timeout;

        /* check if everything was received */
        finished = bitmap_check_full(response.data, state->blk_count);
        /* if not, copy bitmap for another attempt - only missing chunks will be sent */
        if (!finished)
        memcpy(bitmap, response.data, 8);
    }

    /* if done bit is not set, we have to wait a while longer */
    if (finished && !GET_DONE_BIT(response.command)) {
        TickType_t wait_time = CLIENT_SB_MAX_DONE_TIMEOUT;
        TimeOut_t timeout;

        vTaskSetTimeOutState(&timeout);

        for (tries = CLIENT_SB_REPORT_RETRY, finished = 0; tries > 0 && !finished
        && (xTaskCheckForTimeOut(&timeout, &wait_time) == pdFALSE); tries--) {
            /* wait a bit for processing to finish */
            vTaskDelay(CLIENT_SB_REPORT_DELAY);
            /* get report */
            if (!cants_send_msg(msg, 1))
            continue;
            /* wait for response and check done bit */
            if (client_wait_response(msg, &response, FILTER_TYPE_BLOCK, state))
            finished = GET_DONE_BIT(response.command);
        }
    }

    return finished ? cants_client_status_success : cants_client_status_timeout;
}

static uint8_t client_gb_handler(struct cants_msg *msg, struct block_state *state)
{
    uint8_t bitmap[8] = { 0 }, tries, finished;
    struct cants_msg response;

    /* mark all chunks as missing at the beginning */
    bitmap_fill(bitmap, state->blk_count);

    /* get block start */
    msg->command = BLOCK_RA_GB_START << BLOCK_RA_SHIFT;
    msg->length = (state->blk_count + 7) / 8;
    state->state = BLOCK_STATE_DATA;

    for (tries = CLIENT_TRIES, finished = 0; tries && !finished; tries--) {
        /* copy bitmap, which will tell which chunks are missing */
        memcpy(msg->data, bitmap, 8);
        if (!cants_send_msg(msg, 1))
        continue;

        while (!finished && client_wait_response(msg, &response, FILTER_TYPE_BLOCK, state)) {
            uint8_t seq = response.command & 0x3f;

            memcpy(&state->req->u.block.buffer[(uint16_t)seq * 8], response.data, 8);
            bitmap_clr_bit(bitmap, seq);
            finished = bitmap_check_empty(bitmap, state->blk_count);
        }
    }

    return finished ? cants_client_status_success : cants_client_status_timeout;
}

static uint8_t client_block(struct cants_request *req, struct cants_msg *msg, uint8_t type)
{
    struct cants_msg response;
    struct block_state state;
    uint8_t status;

    if (req->u.block.size == 0)
    return cants_client_status_invalid;

    /* constant state fields */
    state.blk_count = (req->u.block.size + 7) / 8;
    state.req = req;

    /* get/set block request */
    msg->command = (state.blk_count - 1) | (BLOCK_RA_REQUEST << BLOCK_RA_SHIFT);
    msg->length = req->u.block.addr_len;
    memcpy(msg->data, req->u.block.addr, 8);
    state.state = BLOCK_STATE_REQUEST;

    if (!client_retry_request(msg, &response, FILTER_TYPE_BLOCK, &state))
    return cants_client_status_timeout;

    /* bail out if nack was received */
    if (response.command == (BLOCK_RA_NACK << BLOCK_RA_SHIFT))
    return cants_client_status_nack;

    if (type == BLOCK_TYPE_GET)
    status = client_gb_handler(msg, &state);
    else
    status = client_sb_handler(msg, &state);

    /* get/set block abort */
    msg->command = BLOCK_RA_ABORT << BLOCK_RA_SHIFT;
    msg->length = 0;
    state.state = BLOCK_STATE_ABORT;

    client_retry_request(msg, &response, FILTER_TYPE_BLOCK, &state);

    return status;
}

static TASK_FUNC void cants_client_task(void *arg)
{
    struct cants_request request;
    struct cants_msg msg;
    uint8_t status;

    (void)arg;

    while (1) {
        if (xQueueReceive(request_queue, &request, portMAX_DELAY)) {
            status = cants_client_status_invalid;

            /* common CAN-TS message field values */
            msg.source = request.source;
            msg.destination = request.destination;
            msg.type = request.type;

            xQueueReset(response_queue);

            switch (request.type) {
                case cants_type_telecommand:
                status = client_telecommand(&request, &msg);
                break;
                case cants_type_telemetry:
                status = client_telemetry(&request, &msg);
                break;
                case cants_type_set_block:
                status = client_block(&request, &msg, BLOCK_TYPE_SET);
                break;
                case cants_type_get_block:
                status = client_block(&request, &msg, BLOCK_TYPE_GET);
                break;
            }

            if (request.finished_cb)
            request.finished_cb(&request, status);
        }
    }
}

static uint8_t client_validate_request(struct cants_request *request)
{
    uint8_t valid = 0;

    switch (request->type) {
        case cants_type_telecommand:
        valid = request->u.tctm.size <= 8;
        break;
        case cants_type_telemetry:
        valid = !request->u.tctm.size;
        break;
        case cants_type_set_block:
        case cants_type_get_block:
        valid = request->u.block.size <= 512 && request->u.block.size > 0 &&
        request->u.block.addr_len <= 8 && request->u.block.addr_len > 0 &&
        request->u.block.buffer;
        break;
    }

    if (!valid && request->finished_cb)
    request->finished_cb(request, cants_client_status_invalid);

    return valid;
}

void cants_client_request(struct cants_request *request, uint16_t wait_time)
{
    if (!client_validate_request(request))
    return;

    if (xQueueSendToBack(request_queue, request, wait_time) == errQUEUE_FULL) {
        if (request->finished_cb)
        request->finished_cb(request, cants_client_status_queue_full);
    }
}

uint8_t cants_client_request_from_isr(struct cants_request *request)
{
    BaseType_t yield = pdFALSE;

    if (!client_validate_request(request))
    return 0;

    if (xQueueSendToBackFromISR(request_queue, request, &yield) == errQUEUE_FULL) {
        if (request->finished_cb)
        request->finished_cb(request, cants_client_status_queue_full);
    }

    return yield;
}

void cants_client_priority_request(struct cants_request *request)
{
    if (!client_validate_request(request))
    return;

    taskENTER_CRITICAL();
    if (uxQueueSpacesAvailable(request_queue) == 0) {
        struct cants_request tmp;

        xQueueReceive(request_queue, &tmp, 0);
        if (tmp.finished_cb)
        tmp.finished_cb(&tmp, cants_client_status_queue_full);
    }
    xQueueSendToFront(request_queue, request, 0);
    taskEXIT_CRITICAL();
}

void client_process_response(struct cants_msg *msg)
{
    xQueueSendToBack(response_queue, msg, 0);
}

void client_init(void)
{
    request_queue = xQueueCreateStatic(REQUEST_QUEUE_LEN, sizeof(struct cants_request), request_queue_buffer, &request_queue_struct);
    response_queue = xQueueCreateStatic(RESPONSE_QUEUE_LEN, sizeof(struct cants_msg), response_queue_buffer, &response_queue_struct);

    #if portUSING_MPU_WRAPPERS
    TaskParameters_t task = {
        cants_client_task,
        "CANTSCLI",
        ARRAY_SIZE(cli_task_stack),
        NULL,
        CLIENT_PRIORITY,
        cli_task_stack,
        DEFAULT_MPU_REGIONS,
        &cli_task_buffer
    };
    xTaskCreateRestrictedStatic(&task, &cants_client_task_handle);
    #else
    cants_client_task_handle = xTaskCreateStatic(cants_client_task, "CANTSCLI", ARRAY_SIZE(cli_task_stack), NULL, CLIENT_PRIORITY, cli_task_stack, &cli_task_buffer);
    #endif
}
