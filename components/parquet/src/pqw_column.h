#ifndef PQW_COLUMN_H
#define PQW_COLUMN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pqw.h"

#define PQW_DELTA_BLOCK_VALUES 128u
#define PQW_DELTA_MINIBLOCKS 4u
#define PQW_DELTA_MINIBLOCK_VALUES 32u
#define PQW_DELTA_HEADER_MAX 18u

typedef struct {
    pqw_type type;
    pqw_encoding encoding;
    pqw_codec codec;
    uint8_t width;
    uint8_t *page;
    size_t capacity;
    size_t length;
    uint32_t count;
    uint32_t value_limit;
    int64_t first;
    int64_t previous;
    void *block;
    uint32_t block_count;
    uint8_t *defined;
    uint8_t *level_prefix;
    uint32_t level_count;
    uint32_t null_count;
    uint32_t level_limit;
    bool has_bounds;
    int64_t min_key;
    int64_t max_key;
} pqw_column_state;

typedef struct {
    const uint8_t *data;
    size_t length;
    uint32_t count;
} pqw_page;

size_t pqw_column_block_bytes(const pqw_column *spec);
size_t pqw_column_level_bytes(const pqw_column *spec, size_t capacity);
size_t pqw_column_page_bytes(const pqw_column *spec, size_t capacity);
void pqw_column_init(pqw_column_state *column, const pqw_column *spec, uint8_t *storage, size_t capacity, void *block);
uint32_t pqw_column_room(const pqw_column_state *column);
void pqw_column_append(pqw_column_state *column, const pqw_value *values, const uint8_t *present, size_t stride,
                       uint32_t count);
pqw_page pqw_column_finish(pqw_column_state *column);
void pqw_column_reset(pqw_column_state *column);
size_t pqw_column_bound(const pqw_column_state *column, bool upper, uint8_t out[8]);

#endif
