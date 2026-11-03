#include "pqw_thrift.h"

#include <string.h>

#include "pqw_bytes.h"

static void emit(pqw_thrift *thrift, const uint8_t *bytes, size_t length)
{
    if (length == 0) {
        return;
    }
    if (!thrift->overflow && thrift->length + length <= thrift->capacity) {
        memcpy(thrift->data + thrift->length, bytes, length);
    } else {
        thrift->overflow = true;
    }
    thrift->length += length;
}

static void emit_byte(pqw_thrift *thrift, uint8_t value)
{
    emit(thrift, &value, 1);
}

static void emit_varint(pqw_thrift *thrift, uint64_t value)
{
    uint8_t buffer[PQW_VARINT_MAX];
    emit(thrift, buffer, pqw_put_varint(buffer, value));
}

static void emit_zigzag(pqw_thrift *thrift, int64_t value)
{
    emit_varint(thrift, pqw_zigzag(value));
}

static void emit_binary(pqw_thrift *thrift, const uint8_t *data, size_t length)
{
    emit_varint(thrift, length);
    emit(thrift, data, length);
}

static void field_header(pqw_thrift *thrift, uint8_t type, int16_t id)
{
    if (thrift->depth == 0) {
        thrift->invalid = true;
        return;
    }
    int16_t *last = &thrift->last_field[thrift->depth - 1];
    if (id <= *last) {
        thrift->invalid = true;
        return;
    }
    int delta = id - *last;
    if (delta <= 15) {
        emit_byte(thrift, (uint8_t)(delta << 4 | type));
    } else {
        emit_byte(thrift, type);
        emit_zigzag(thrift, id);
    }
    *last = id;
}

void pqw_thrift_init(pqw_thrift *thrift, uint8_t *data, size_t capacity)
{
    memset(thrift, 0, sizeof(*thrift));
    thrift->data = data;
    thrift->capacity = capacity;
}

void pqw_thrift_restart_output(pqw_thrift *thrift)
{
    thrift->length = 0;
    thrift->overflow = false;
}

bool pqw_thrift_ok(const pqw_thrift *thrift)
{
    return !thrift->overflow && !thrift->invalid;
}

void pqw_thrift_struct_begin(pqw_thrift *thrift)
{
    if (thrift->depth >= PQW_THRIFT_MAX_DEPTH) {
        thrift->invalid = true;
        return;
    }
    thrift->last_field[thrift->depth++] = 0;
}

void pqw_thrift_struct_end(pqw_thrift *thrift)
{
    if (thrift->depth == 0) {
        thrift->invalid = true;
        return;
    }
    emit_byte(thrift, PQW_TC_STOP);
    thrift->depth--;
}

void pqw_thrift_field_struct_begin(pqw_thrift *thrift, int16_t id)
{
    field_header(thrift, PQW_TC_STRUCT, id);
    pqw_thrift_struct_begin(thrift);
}

void pqw_thrift_field_list_begin(pqw_thrift *thrift, int16_t id, uint8_t element_type, uint32_t count)
{
    field_header(thrift, PQW_TC_LIST, id);
    if (count < 15) {
        emit_byte(thrift, (uint8_t)(count << 4 | element_type));
    } else {
        emit_byte(thrift, (uint8_t)(0xF0u | element_type));
        emit_varint(thrift, count);
    }
}

void pqw_thrift_field_bool(pqw_thrift *thrift, int16_t id, bool value)
{
    field_header(thrift, value ? PQW_TC_TRUE : PQW_TC_FALSE, id);
}

void pqw_thrift_field_byte(pqw_thrift *thrift, int16_t id, int8_t value)
{
    field_header(thrift, PQW_TC_BYTE, id);
    emit_byte(thrift, (uint8_t)value);
}

void pqw_thrift_field_i32(pqw_thrift *thrift, int16_t id, int32_t value)
{
    field_header(thrift, PQW_TC_I32, id);
    emit_zigzag(thrift, value);
}

void pqw_thrift_field_i64(pqw_thrift *thrift, int16_t id, int64_t value)
{
    field_header(thrift, PQW_TC_I64, id);
    emit_zigzag(thrift, value);
}

void pqw_thrift_field_binary(pqw_thrift *thrift, int16_t id, const uint8_t *data, size_t length)
{
    field_header(thrift, PQW_TC_BINARY, id);
    emit_binary(thrift, data, length);
}

void pqw_thrift_field_string(pqw_thrift *thrift, int16_t id, const char *value)
{
    pqw_thrift_field_binary(thrift, id, (const uint8_t *)value, strlen(value));
}

void pqw_thrift_element_i32(pqw_thrift *thrift, int32_t value)
{
    emit_zigzag(thrift, value);
}

void pqw_thrift_element_string(pqw_thrift *thrift, const char *value)
{
    emit_binary(thrift, (const uint8_t *)value, strlen(value));
}
