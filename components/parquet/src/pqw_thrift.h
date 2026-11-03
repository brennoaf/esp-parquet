#ifndef PQW_THRIFT_H
#define PQW_THRIFT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PQW_THRIFT_MAX_DEPTH 8

enum {
    PQW_TC_STOP = 0,
    PQW_TC_TRUE = 1,
    PQW_TC_FALSE = 2,
    PQW_TC_BYTE = 3,
    PQW_TC_I32 = 5,
    PQW_TC_I64 = 6,
    PQW_TC_BINARY = 8,
    PQW_TC_LIST = 9,
    PQW_TC_STRUCT = 12,
};

typedef struct {
    uint8_t *data;
    size_t capacity;
    size_t length;
    int16_t last_field[PQW_THRIFT_MAX_DEPTH];
    uint8_t depth;
    bool overflow;
    bool invalid;
} pqw_thrift;

void pqw_thrift_init(pqw_thrift *thrift, uint8_t *data, size_t capacity);
void pqw_thrift_restart_output(pqw_thrift *thrift);
bool pqw_thrift_ok(const pqw_thrift *thrift);
void pqw_thrift_struct_begin(pqw_thrift *thrift);
void pqw_thrift_struct_end(pqw_thrift *thrift);
void pqw_thrift_field_struct_begin(pqw_thrift *thrift, int16_t id);
void pqw_thrift_field_list_begin(pqw_thrift *thrift, int16_t id, uint8_t element_type, uint32_t count);
void pqw_thrift_field_bool(pqw_thrift *thrift, int16_t id, bool value);
void pqw_thrift_field_byte(pqw_thrift *thrift, int16_t id, int8_t value);
void pqw_thrift_field_i32(pqw_thrift *thrift, int16_t id, int32_t value);
void pqw_thrift_field_i64(pqw_thrift *thrift, int16_t id, int64_t value);
void pqw_thrift_field_binary(pqw_thrift *thrift, int16_t id, const uint8_t *data, size_t length);
void pqw_thrift_field_string(pqw_thrift *thrift, int16_t id, const char *value);
void pqw_thrift_element_i32(pqw_thrift *thrift, int32_t value);
void pqw_thrift_element_string(pqw_thrift *thrift, const char *value);

#endif
