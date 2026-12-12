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
#define PQW_BOUND_MAX_BYTES 64u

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
    uint8_t *bound_min;
    uint8_t *bound_max;
    uint8_t bound_min_length;
    uint8_t bound_max_length;
    bool bounds_abandoned;
    bool dictionary_active;
    uint8_t *dictionary;
    size_t dictionary_capacity;
    size_t dictionary_length;
    uint32_t dictionary_entries;
    uint32_t dictionary_limit;
    uint32_t *dictionary_offsets;
    uint16_t *dictionary_slots;
    uint32_t dictionary_slot_mask;
    uint16_t *dictionary_indices;
    uint32_t last_entry;
    uint32_t bounded_entries;
    uint64_t plain_bytes;
    uint32_t plain_groups_left;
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
uint32_t pqw_column_reserve(pqw_column_state *column, const pqw_value *values, const uint8_t *present, size_t stride,
                            uint32_t count);
size_t pqw_column_max_value_bytes(const pqw_column *spec, size_t capacity);
size_t pqw_column_worst_bytes(const pqw_column_state *column, const pqw_value *values, const uint8_t *present,
                              size_t stride, uint32_t count);
pqw_encoding pqw_column_page_encoding(const pqw_column_state *column);
pqw_page pqw_column_dictionary_page(const pqw_column_state *column);
void pqw_column_append(pqw_column_state *column, const pqw_value *values, const uint8_t *present, size_t stride,
                       uint32_t count);
pqw_page pqw_column_finish(pqw_column_state *column);
void pqw_column_reset(pqw_column_state *column);
bool pqw_column_bound(const pqw_column_state *column, bool upper, uint8_t out[PQW_BOUND_MAX_BYTES], size_t *length);

#endif
