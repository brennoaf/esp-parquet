#include <string.h>

#include "pqr_internal.h"

#define MAX_SKIP_DEPTH 32u

void pqr_tin_memory(pqr_tin *tin, const uint8_t *data, size_t length)
{
    memset(tin, 0, sizeof(*tin));
    tin->pos = data;
    tin->limit = data + length;
}

void pqr_tin_source(pqr_tin *tin, const pqr_source *source, uint64_t offset, uint64_t length, uint8_t *window,
                    size_t capacity)
{
    memset(tin, 0, sizeof(*tin));
    tin->source = source;
    tin->next = offset;
    tin->end = offset + length;
    tin->window = window;
    tin->capacity = capacity;
    tin->pos = window;
    tin->limit = window;
}

static bool refill(pqr_tin *tin)
{
    if (tin->status != PQR_OK) {
        return false;
    }
    if (!tin->source || tin->next >= tin->end) {
        tin->status = PQR_ERR_FORMAT;
        return false;
    }
    uint64_t remaining = tin->end - tin->next;
    size_t length = remaining < tin->capacity ? (size_t)remaining : tin->capacity;
    pqr_status status = tin->source->read(tin->source->context, tin->next, tin->window, length);
    if (status != PQR_OK) {
        tin->status = status;
        return false;
    }
    tin->next += length;
    tin->pos = tin->window;
    tin->limit = tin->window + length;
    return true;
}

uint64_t pqr_tin_offset(const pqr_tin *tin)
{
    return tin->next - (uint64_t)(tin->limit - tin->pos);
}

uint8_t pqr_tin_byte(pqr_tin *tin)
{
    if (tin->pos == tin->limit && !refill(tin)) {
        return 0;
    }
    return *tin->pos++;
}

uint64_t pqr_tin_varint(pqr_tin *tin)
{
    uint64_t value = 0;
    for (unsigned shift = 0; shift < 64; shift += 7) {
        uint8_t byte = pqr_tin_byte(tin);
        value |= (uint64_t)(byte & 0x7Fu) << shift;
        if ((byte & 0x80u) == 0) {
            return value;
        }
    }
    tin->status = PQR_ERR_FORMAT;
    return 0;
}

static int64_t unzigzag(uint64_t value)
{
    return (int64_t)(value >> 1) ^ -(int64_t)(value & 1u);
}

int32_t pqr_tin_i32(pqr_tin *tin)
{
    return (int32_t)unzigzag(pqr_tin_varint(tin));
}

int64_t pqr_tin_i64(pqr_tin *tin)
{
    return unzigzag(pqr_tin_varint(tin));
}

bool pqr_tin_field(pqr_tin *tin, int16_t *last, uint8_t *type, int16_t *id)
{
    uint8_t header = pqr_tin_byte(tin);
    if (header == PQR_TC_STOP || tin->status != PQR_OK) {
        return false;
    }
    *type = header & 0x0Fu;
    uint8_t delta = header >> 4;
    *id = delta != 0 ? (int16_t)(*last + delta) : (int16_t)pqr_tin_i32(tin);
    *last = *id;
    return tin->status == PQR_OK;
}

uint32_t pqr_tin_list(pqr_tin *tin, uint8_t *element_type)
{
    uint8_t header = pqr_tin_byte(tin);
    *element_type = header & 0x0Fu;
    uint64_t count = header >> 4;
    if (count == 15) {
        count = pqr_tin_varint(tin);
    }
    if (count > UINT32_MAX) {
        tin->status = PQR_ERR_FORMAT;
        return 0;
    }
    return (uint32_t)count;
}

uint32_t pqr_tin_binary_length(pqr_tin *tin)
{
    uint64_t length = pqr_tin_varint(tin);
    if (length > UINT32_MAX) {
        tin->status = PQR_ERR_FORMAT;
        return 0;
    }
    return (uint32_t)length;
}

void pqr_tin_copy(pqr_tin *tin, uint8_t *out, size_t length)
{
    while (length > 0 && tin->status == PQR_OK) {
        if (tin->pos == tin->limit && !refill(tin)) {
            return;
        }
        size_t available = (size_t)(tin->limit - tin->pos);
        size_t chunk = length < available ? length : available;
        if (out) {
            memcpy(out, tin->pos, chunk);
            out += chunk;
        }
        tin->pos += chunk;
        length -= chunk;
    }
}

void pqr_tin_skip_bytes(pqr_tin *tin, uint64_t length)
{
    while (length > 0 && tin->status == PQR_OK) {
        size_t available = (size_t)(tin->limit - tin->pos);
        if (available == 0) {
            if (tin->source && tin->next < tin->end && length > tin->capacity) {
                uint64_t jump = length - tin->capacity < tin->end - tin->next ? length - tin->capacity
                                                                            : tin->end - tin->next;
                tin->next += jump;
                length -= jump;
                continue;
            }
            if (!refill(tin)) {
                return;
            }
            continue;
        }
        size_t chunk = length < available ? (size_t)length : available;
        tin->pos += chunk;
        length -= chunk;
    }
}

static void skip_element(pqr_tin *tin, uint8_t type, unsigned depth)
{
    if (type == PQR_TC_TRUE || type == PQR_TC_FALSE) {
        pqr_tin_byte(tin);
    } else {
        pqr_tin_skip(tin, type, depth);
    }
}

void pqr_tin_skip(pqr_tin *tin, uint8_t type, unsigned depth)
{
    if (depth > MAX_SKIP_DEPTH) {
        tin->status = PQR_ERR_FORMAT;
        return;
    }
    switch (type) {
    case PQR_TC_TRUE:
    case PQR_TC_FALSE:
        return;
    case PQR_TC_BYTE:
        pqr_tin_byte(tin);
        return;
    case PQR_TC_I16:
    case PQR_TC_I32:
    case PQR_TC_I64:
        pqr_tin_varint(tin);
        return;
    case PQR_TC_DOUBLE:
        pqr_tin_skip_bytes(tin, 8);
        return;
    case PQR_TC_BINARY:
        pqr_tin_skip_bytes(tin, pqr_tin_binary_length(tin));
        return;
    case PQR_TC_LIST:
    case PQR_TC_SET: {
        uint8_t element;
        uint32_t count = pqr_tin_list(tin, &element);
        for (uint32_t i = 0; i < count && tin->status == PQR_OK; i++) {
            skip_element(tin, element, depth + 1);
        }
        return;
    }
    case PQR_TC_MAP: {
        uint64_t count = pqr_tin_varint(tin);
        if (count == 0) {
            return;
        }
        uint8_t types = pqr_tin_byte(tin);
        for (uint64_t i = 0; i < count && tin->status == PQR_OK; i++) {
            skip_element(tin, types >> 4, depth + 1);
            skip_element(tin, types & 0x0Fu, depth + 1);
        }
        return;
    }
    case PQR_TC_STRUCT: {
        int16_t last = 0;
        uint8_t field_type;
        int16_t id;
        while (pqr_tin_field(tin, &last, &field_type, &id)) {
            pqr_tin_skip(tin, field_type, depth + 1);
        }
        return;
    }
    default:
        tin->status = PQR_ERR_FORMAT;
        return;
    }
}
