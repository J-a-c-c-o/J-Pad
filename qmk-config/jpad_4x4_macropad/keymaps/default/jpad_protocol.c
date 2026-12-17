// SPDX-License-Identifier: GPL-2.0-or-later
#include "jpad_protocol.h"

#include <string.h>

#include "debug.h"
#include "raw_hid.h"

_Static_assert(JPAD_FRAGMENT_PAYLOAD_SIZE == JPAD_RESPONSE_PAYLOAD_SIZE, "Fragments and responses must fit the same report");

// Set JPAD_PROTOCOL_TRACE=1 in rules.mk to log every report that arrives, not
// just the ones that are rejected.
#ifndef JPAD_PROTOCOL_TRACE
#    define JPAD_PROTOCOL_TRACE 0
#endif

#define JPAD_HEX_BYTES 12

static const char *command_name(uint8_t command)
{
    switch (command)
    {
        case JPAD_CMD_SET_ENCODER:
            return "set encoder";
        case JPAD_CMD_SET_MACRO:
            return "set macro";
        case JPAD_CMD_SET_REPEAT:
            return "set repeat";
        case JPAD_CMD_GET_LAYOUT:
            return "get layout";
        case JPAD_CMD_SET_LAYOUT:
            return "set layout";
        case JPAD_CMD_SAVE_LAYOUT:
            return "save layout";
        case JPAD_CMD_RESET_LAYOUT:
            return "reset layout";
        case JPAD_CMD_PING:
            return "ping";
        default:
            return "unknown";
    }
}

static const char *error_name(uint8_t error)
{
    switch (error)
    {
        case JPAD_ERROR_UNSUPPORTED_COMMAND:
            return "unsupported command";
        case JPAD_ERROR_MALFORMED_PACKET:
            return "malformed packet";
        case JPAD_ERROR_LAYOUT_REJECTED:
            return "layout rejected";
        default:
            return "unknown error";
    }
}

// Prints the first bytes of a report so a shifted or truncated packet is easy
// to recognise in `qmk console`.
static void log_hex(const char *label, const uint8_t *data, uint16_t length)
{
    char    hex[3 * JPAD_HEX_BYTES + 1];
    uint8_t shown  = length < JPAD_HEX_BYTES ? (uint8_t)length : JPAD_HEX_BYTES;
    uint8_t offset = 0;

    for (uint8_t index = 0; index < shown; index++)
    {
        if (index > 0)
        {
            hex[offset++] = ' ';
        }
        hex[offset++] = "0123456789ABCDEF"[data[index] >> 4];
        hex[offset++] = "0123456789ABCDEF"[data[index] & 0x0F];
    }
    hex[offset] = '\0';

    dprintf("jpad: %s (len %u): %s%s\n", label, length, hex, length > shown ? " ..." : "");
}

static uint8_t blob[JPAD_BLOB_MAX];
static uint16_t blob_length = 0;

static bool fragment_active = false;
static uint8_t fragment_transaction = 0;
static uint8_t fragment_command = 0;
static uint16_t fragment_total = 0;
static uint16_t fragment_next = 0;

static bool save_pending = false;
static uint8_t save_transaction = 0;

static void send_response(uint8_t command, uint8_t transaction, uint16_t index, uint16_t total, const uint8_t *payload, uint8_t length)
{
    uint8_t report[RAW_EPSIZE];
    memset(report, 0, sizeof(report));

    if (length > JPAD_RESPONSE_PAYLOAD_SIZE)
    {
        length = JPAD_RESPONSE_PAYLOAD_SIZE;
    }

    report[0] = command;
    report[1] = transaction;
    report[2] = (uint8_t)(index & 0xFF);
    report[3] = (uint8_t)(index >> 8);
    report[4] = (uint8_t)(total & 0xFF);
    report[5] = (uint8_t)(total >> 8);
    report[6] = length;
    if (length > 0 && payload != NULL)
    {
        memcpy(&report[JPAD_RESPONSE_HEADER_SIZE], payload, length);
    }

    raw_hid_send(report, RAW_EPSIZE);
}

static void send_error(uint8_t error)
{
    uint8_t report[RAW_EPSIZE];
    memset(report, 0, sizeof(report));
    report[0] = JPAD_RSP_ERROR;
    report[1] = error;
    dprintf("jpad: -> error %u (%s)\n", error, error_name(error));
    raw_hid_send(report, RAW_EPSIZE);
}

static void reset_fragment_transaction(void)
{
    fragment_active = false;
    fragment_transaction = 0;
    fragment_total = 0;
    fragment_next = 0;
    fragment_command = 0;
    blob_length = 0;
}

static bool apply_macro_payload(const uint8_t *data, uint16_t length)
{
    if (length < 5)
    {
        dprintf("jpad: macro payload needs at least 5 bytes, got %u\n", length);
        return false;
    }

    uint8_t layer = data[0];
    uint8_t index = data[1];
    uint8_t step_count = data[2];
    uint16_t delay_ms = (uint16_t)((uint16_t)data[3] | ((uint16_t)data[4] << 8));

    jpad_macro_t *macro = jpad_config_macro(layer, index);
    if (macro == NULL)
    {
        dprintf("jpad: macro layer %u slot %u is out of range (layers 0..%u, slots 0..%u)\n", layer, index, JPAD_NUM_LAYERS - 1, JPAD_NUM_MACROS - 1);
        return false;
    }

    if (step_count > JPAD_MAX_STEPS)
    {
        dprintf("jpad: macro has %u steps, at most %u fit\n", step_count, JPAD_MAX_STEPS);
        return false;
    }

    // Parse into a scratch copy so a rejected payload leaves the live slot alone.
    jpad_macro_t updated;
    memset(&updated, 0, sizeof(updated));
    updated.step_count = step_count;
    updated.delay_ms = delay_ms;
    updated.repeat_interval = macro->repeat_interval;

    uint16_t offset = 5;
    for (uint8_t step_index = 0; step_index < step_count; step_index++)
    {
        if (offset + 1 > length)
        {
            dprintf("jpad: macro payload ended before step %u\n", step_index);
            return false;
        }

        uint8_t key_count = data[offset++];
        if (key_count > JPAD_MAX_STEP_KEYS)
        {
            dprintf("jpad: step %u has %u keycodes, at most %u fit\n", step_index, key_count, JPAD_MAX_STEP_KEYS);
            return false;
        }

        updated.steps[step_index].key_count = key_count;
        for (uint8_t key_index = 0; key_index < key_count; key_index++)
        {
            if (offset + 2 > length)
            {
                dprintf("jpad: macro payload ended in step %u key %u\n", step_index, key_index);
                return false;
            }
            updated.steps[step_index].keys[key_index] = (uint16_t)((uint16_t)data[offset] | ((uint16_t)data[offset + 1] << 8));
            offset += 2;
        }
    }

    if (offset != length)
    {
        dprintf("jpad: macro payload has %u trailing bytes\n", length - offset);
        return false;
    }

    *macro = updated;
    dprintf("jpad: macro update layer %d slot %d steps %d delay %d\n", layer, index, step_count, delay_ms);
    return true;
}

static void handle_set_encoder(const uint8_t *data, uint8_t length)
{
    if (length < 6)
    {
        dprintf("jpad: set encoder needs at least 6 bytes, got %u\n", length);
        log_hex("set encoder report", data, length);
        send_error(JPAD_ERROR_MALFORMED_PACKET);
        return;
    }

    jpad_encoder_t *encoder = jpad_config_encoder(data[1]);
    if (encoder == NULL)
    {
        dprintf("jpad: set encoder layer %u is out of range (0..%u)\n", data[1], JPAD_NUM_LAYERS - 1);
        log_hex("set encoder report", data, length);
        send_error(JPAD_ERROR_MALFORMED_PACKET);
        return;
    }

    encoder->clockwise = (int16_t)((uint16_t)data[2] | ((uint16_t)data[3] << 8));
    encoder->counterclockwise = (int16_t)((uint16_t)data[4] | ((uint16_t)data[5] << 8));
    dprintf("jpad: encoder update layer %d\n", data[1]);
}

static void handle_set_repeat(const uint8_t *data, uint8_t length)
{
    if (length < 5)
    {
        dprintf("jpad: set repeat needs at least 5 bytes, got %u\n", length);
        log_hex("set repeat report", data, length);
        send_error(JPAD_ERROR_MALFORMED_PACKET);
        return;
    }

    jpad_macro_t *macro = jpad_config_macro(data[1], data[2]);
    if (macro == NULL)
    {
        dprintf("jpad: set repeat layer %u slot %u is out of range (layers 0..%u, slots 0..%u)\n", data[1], data[2], JPAD_NUM_LAYERS - 1, JPAD_NUM_MACROS - 1);
        log_hex("set repeat report", data, length);
        send_error(JPAD_ERROR_MALFORMED_PACKET);
        return;
    }

    macro->repeat_interval = (uint16_t)data[3] | ((uint16_t)data[4] << 8);
    dprintf("jpad: repeat update layer %d slot %d interval %d\n", data[1], data[2], macro->repeat_interval);
}

static void handle_fragment(const uint8_t *data, uint8_t length)
{
    uint8_t command = data[0];

    if (length < JPAD_FRAGMENT_HEADER_SIZE + 1)
    {
        dprintf("jpad: %s fragment needs at least %u bytes, got %u\n", command_name(command), JPAD_FRAGMENT_HEADER_SIZE + 1, length);
        log_hex("fragment report", data, length);
        reset_fragment_transaction();
        send_error(JPAD_ERROR_MALFORMED_PACKET);
        return;
    }

    uint8_t transaction = data[1];
    uint16_t total = (uint16_t)data[2] | ((uint16_t)data[3] << 8);
    uint16_t index = (uint16_t)data[4] | ((uint16_t)data[5] << 8);
    uint8_t payload_length = data[6];

    if (total == 0 || index >= total || payload_length > length - JPAD_FRAGMENT_HEADER_SIZE)
    {
        dprintf("jpad: bad %s fragment header: transaction %u, index %u of %u, payload %u bytes, report %u bytes (payload limit %u)\n", command_name(command), transaction, index, total, payload_length, length, length - JPAD_FRAGMENT_HEADER_SIZE);
        log_hex("fragment report", data, length);
        reset_fragment_transaction();
        send_error(JPAD_ERROR_MALFORMED_PACKET);
        return;
    }

    if (index == 0)
    {
        reset_fragment_transaction();
        fragment_active = true;
        fragment_transaction = transaction;
        fragment_total = total;
        fragment_next = 0;
        fragment_command = command;
    }

    if (!fragment_active || transaction != fragment_transaction || total != fragment_total || command != fragment_command)
    {
        dprintf("jpad: fragment does not match the open transfer: transaction %u (open %u), total %u (open %u), command %u (open %u), active %d\n", transaction, fragment_transaction, total, fragment_total, command, fragment_command, fragment_active);
        log_hex("fragment report", data, length);
        reset_fragment_transaction();
        send_error(JPAD_ERROR_MALFORMED_PACKET);
        return;
    }

    if (index != fragment_next)
    {
        dprintf("jpad: fragment %u arrived, expected %u (transaction %u)\n", index, fragment_next, transaction);
        log_hex("fragment report", data, length);
        reset_fragment_transaction();
        send_error(JPAD_ERROR_MALFORMED_PACKET);
        return;
    }

    if (blob_length + payload_length > sizeof(blob))
    {
        dprintf("jpad: layout payload too large: %u + %u bytes does not fit in %u\n", blob_length, payload_length, sizeof(blob));
        reset_fragment_transaction();
        send_error(JPAD_ERROR_LAYOUT_REJECTED);
        return;
    }

    memcpy(&blob[blob_length], &data[JPAD_FRAGMENT_HEADER_SIZE], payload_length);
    blob_length += payload_length;
    fragment_next++;

    if (fragment_next < fragment_total)
    {
        return;
    }

    bool accepted = command == JPAD_CMD_SET_LAYOUT ? jpad_config_deserialize(blob, blob_length) : apply_macro_payload(blob, blob_length);
    if (accepted)
    {
        jpad_config_mark_dirty();
    }
    else
    {
        dprintf("jpad: rejected %s payload of %u bytes\n", command_name(command), blob_length);
        log_hex("payload start", blob, blob_length);
        send_error(JPAD_ERROR_LAYOUT_REJECTED);
    }

    reset_fragment_transaction();
}

static void handle_get_layout(const uint8_t *data, uint8_t length)
{
    if (length < 4)
    {
        dprintf("jpad: get layout needs at least 4 bytes, got %u\n", length);
        log_hex("get layout report", data, length);
        send_error(JPAD_ERROR_MALFORMED_PACKET);
        return;
    }

    uint8_t transaction = data[1];
    uint16_t index = (uint16_t)data[2] | ((uint16_t)data[3] << 8);

    uint16_t total_length = jpad_config_serialize(blob, sizeof(blob));
    if (total_length == 0)
    {
        dprintf("jpad: could not serialize the layout\n");
        send_error(JPAD_ERROR_LAYOUT_REJECTED);
        return;
    }

    uint16_t total_fragments = (uint16_t)((total_length + JPAD_FRAGMENT_PAYLOAD_SIZE - 1) / JPAD_FRAGMENT_PAYLOAD_SIZE);
    if (index >= total_fragments)
    {
        dprintf("jpad: requested layout fragment %u, but only %u exist (%u bytes)\n", index, total_fragments, total_length);
        send_error(JPAD_ERROR_MALFORMED_PACKET);
        return;
    }

    uint16_t offset = (uint16_t)(index * JPAD_FRAGMENT_PAYLOAD_SIZE);
    uint16_t payload_length = (uint16_t)(total_length - offset);
    if (payload_length > JPAD_FRAGMENT_PAYLOAD_SIZE)
    {
        payload_length = JPAD_FRAGMENT_PAYLOAD_SIZE;
    }

    send_response(JPAD_RSP_GET_LAYOUT, transaction, index, total_fragments, &blob[offset], (uint8_t)payload_length);
}

static void handle_ping(const uint8_t *data, uint8_t length)
{
    if (length < 2)
    {
        dprintf("jpad: ping needs at least 2 bytes, got %u\n", length);
        log_hex("ping report", data, length);
        send_error(JPAD_ERROR_MALFORMED_PACKET);
        return;
    }

    uint16_t stored = jpad_config_stored_length();
    uint8_t payload[6] = {
        JPAD_NUM_LAYERS,
        JPAD_NUM_MACROS,
        (uint8_t)(jpad_config_is_dirty() ? 1 : 0),
        (uint8_t)jpad_config_source(),
        (uint8_t)(stored & 0xFF),
        (uint8_t)(stored >> 8),
    };
    send_response(JPAD_RSP_PING, data[1], 0, 0, payload, sizeof(payload));
}

static void handle_save_layout(const uint8_t *data, uint8_t length)
{
    if (length < 2)
    {
        dprintf("jpad: save layout needs at least 2 bytes, got %u\n", length);
        log_hex("save layout report", data, length);
        send_error(JPAD_ERROR_MALFORMED_PACKET);
        return;
    }

    if (save_pending)
    {
        dprintf("jpad: save already in progress\n");
        send_error(JPAD_ERROR_MALFORMED_PACKET);
        return;
    }

    save_pending = true;
    save_transaction = data[1];
}

static void handle_reset_layout(const uint8_t *data, uint8_t length)
{
    if (length < 2)
    {
        dprintf("jpad: reset layout needs at least 2 bytes, got %u\n", length);
        log_hex("reset layout report", data, length);
        send_error(JPAD_ERROR_MALFORMED_PACKET);
        return;
    }

    jpad_config_load_defaults();
    jpad_config_mark_dirty();
    send_response(JPAD_RSP_RESET_LAYOUT, data[1], 0, 0, NULL, 0);
}

void jpad_protocol_receive(uint8_t *data, uint8_t length)
{
    if (data == NULL || length < 2)
    {
        dprintf("jpad: ignoring a report of %u bytes, every command needs at least 2\n", length);
        if (data != NULL)
        {
            log_hex("short report", data, length);
        }
        return;
    }

#if JPAD_PROTOCOL_TRACE
    dprintf("jpad: rx command %u (%s), %u bytes\n", data[0], command_name(data[0]), length);
#endif

    switch (data[0])
    {
        case JPAD_CMD_SET_ENCODER:
            handle_set_encoder(data, length);
            break;
        case JPAD_CMD_SET_MACRO:
        case JPAD_CMD_SET_LAYOUT:
            handle_fragment(data, length);
            break;
        case JPAD_CMD_SET_REPEAT:
            handle_set_repeat(data, length);
            break;
        case JPAD_CMD_GET_LAYOUT:
            handle_get_layout(data, length);
            break;
        case JPAD_CMD_SAVE_LAYOUT:
            handle_save_layout(data, length);
            break;
        case JPAD_CMD_RESET_LAYOUT:
            handle_reset_layout(data, length);
            break;
        case JPAD_CMD_PING:
            handle_ping(data, length);
            break;
        default:
            dprintf("jpad: unknown command %u (%s), %u bytes\n", data[0], command_name(data[0]), length);
            log_hex("unknown command report", data, length);
            send_error(JPAD_ERROR_UNSUPPORTED_COMMAND);
            break;
    }
}

void jpad_protocol_task(void)
{
    if (!save_pending)
    {
        return;
    }

    save_pending = false;
    jpad_config_save();
    send_response(JPAD_RSP_SAVE_LAYOUT, save_transaction, 0, 0, NULL, 0);
}

void jpad_protocol_init(void)
{
    reset_fragment_transaction();
    save_pending = false;
    save_transaction = 0;
}
