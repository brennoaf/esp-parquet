#include "pqw_column.h"

#include <string.h>

#include "pqw_bytes.h"

#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "pqw requires a little-endian target"
#endif

#define FLOAT_ORDER_MASK UINT32_C(0x7FFFFFFF)
#define DOUBLE_ORDER_MASK UINT64_C(0x7FFFFFFFFFFFFFFF)
#define FLOAT_INFINITY_BITS UINT32_C(0x7F800000)
#define DOUBLE_INFINITY_BITS UINT64_C(0x7FF0000000000000)
#define LEVEL_LENGTH_BYTES 4u
#define LEVEL_SLACK_BYTES 16u
#define LEVEL_LITERAL_RUN_BYTES 63u
#define LEVEL_MIN_RLE_BYTES 3u
#define PAGE_ALIGNMENT 8u
#define PAGE_BYTES_PER_LEVEL 2u
#define BYTE_ARRAY_LENGTH_BYTES 4u
#define DICTIONARY_ENTRY_DIVISOR 32u
#define DICTIONARY_MAX_ENTRIES 32768u
#define DICTIONARY_INDEX_HEADROOM 8u
#define DICTIONARY_PAGE_SLACK 32u
#define DICTIONARY_MIN_RUN 8u
#define DICTIONARY_GROUP_VALUES 8u
#define DICTIONARY_MAX_LITERAL_GROUPS 63u
#define DICTIONARY_PLAIN_GROUPS 16u
#define DICTIONARY_GAIN_NUMERATOR 3u
#define DICTIONARY_GAIN_DENOMINATOR 4u
#define HASH_SAMPLE_BYTES 32u
#define HASH_OFFSET UINT32_C(2166136261)
#define HASH_PRIME UINT32_C(16777619)
#define COLUMN_WORST_OVERHEAD 32u

static uint8_t type_width(pqw_type type)
{
    return type == PQW_INT32 || type == PQW_FLOAT || type == PQW_BYTE_ARRAY ? 4 : 8;
}

static size_t delta_worst_block(pqw_type type)
{
    size_t width_bits = type == PQW_INT32 ? 32 : 64;
    size_t min_delta = type == PQW_INT32 ? 5 : PQW_VARINT_MAX;
    return min_delta + PQW_DELTA_MINIBLOCKS + PQW_DELTA_BLOCK_VALUES * width_bits / 8;
}

static uint32_t bits32(const pqw_value *value)
{
    return (uint32_t)value->i32;
}

static uint64_t bits64(const pqw_value *value)
{
    return (uint64_t)value->i64;
}

static int32_t float_key(uint32_t bits)
{
    return (int32_t)(bits ^ (((uint32_t)0 - (bits >> 31)) & FLOAT_ORDER_MASK));
}

static int64_t double_key(uint64_t bits)
{
    return (int64_t)(bits ^ (((uint64_t)0 - (bits >> 63)) & DOUBLE_ORDER_MASK));
}

static void merge_bounds(pqw_column_state *column, int64_t low, int64_t high)
{
    if (!column->has_bounds || low < column->min_key) column->min_key = low;
    if (!column->has_bounds || high > column->max_key) column->max_key = high;
    column->has_bounds = true;
}

static void bounds_int32(pqw_column_state *column, const pqw_value *values, size_t stride, uint32_t count)
{
    int32_t low = values[0].i32;
    int32_t high = low;
    for (uint32_t i = 1; i < count; i++) {
        int32_t value = values[(size_t)i * stride].i32;
        if (value < low) low = value;
        if (value > high) high = value;
    }
    merge_bounds(column, low, high);
}

static void bounds_int64(pqw_column_state *column, const pqw_value *values, size_t stride, uint32_t count)
{
    int64_t low = values[0].i64;
    int64_t high = low;
    for (uint32_t i = 1; i < count; i++) {
        int64_t value = values[(size_t)i * stride].i64;
        if (value < low) low = value;
        if (value > high) high = value;
    }
    merge_bounds(column, low, high);
}

static void bounds_float(pqw_column_state *column, const pqw_value *values, size_t stride, uint32_t count)
{
    bool found = false;
    int32_t low = 0;
    int32_t high = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t bits = bits32(&values[(size_t)i * stride]);
        if ((bits & FLOAT_ORDER_MASK) > FLOAT_INFINITY_BITS) continue;
        int32_t key = float_key(bits);
        if (!found) {
            low = high = key;
            found = true;
        } else {
            if (key < low) low = key;
            if (key > high) high = key;
        }
    }
    if (found) merge_bounds(column, low, high);
}

static void bounds_double(pqw_column_state *column, const pqw_value *values, size_t stride, uint32_t count)
{
    bool found = false;
    int64_t low = 0;
    int64_t high = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t bits = bits64(&values[(size_t)i * stride]);
        if ((bits & DOUBLE_ORDER_MASK) > DOUBLE_INFINITY_BITS) continue;
        int64_t key = double_key(bits);
        if (!found) {
            low = high = key;
            found = true;
        } else {
            if (key < low) low = key;
            if (key > high) high = key;
        }
    }
    if (found) merge_bounds(column, low, high);
}

static void update_bounds(pqw_column_state *column, const pqw_value *values, size_t stride, uint32_t count)
{
    switch (column->type) {
    case PQW_INT32: bounds_int32(column, values, stride, count); break;
    case PQW_INT64: bounds_int64(column, values, stride, count); break;
    case PQW_FLOAT: bounds_float(column, values, stride, count); break;
    case PQW_DOUBLE: bounds_double(column, values, stride, count); break;
    case PQW_BYTE_ARRAY: break;
    }
}

static int compare_bytes(const uint8_t *left, size_t left_length, const uint8_t *right, size_t right_length)
{
    size_t shared = left_length < right_length ? left_length : right_length;
    int order = shared ? memcmp(left, right, shared) : 0;
    if (order != 0) {
        return order;
    }
    return left_length < right_length ? -1 : left_length > right_length ? 1 : 0;
}

static void store_bound(uint8_t *bound, uint8_t *length, const uint8_t *data, size_t size)
{
    if (size > 0) {
        memcpy(bound, data, size);
    }
    *length = (uint8_t)size;
}

static void merge_bytes_bound(pqw_column_state *column, const uint8_t *data, size_t length)
{
    if (column->bounds_abandoned) {
        return;
    }
    bool below = !column->has_bounds || compare_bytes(data, length, column->bound_min, column->bound_min_length) < 0;
    bool above = !column->has_bounds || compare_bytes(data, length, column->bound_max, column->bound_max_length) > 0;
    if (!below && !above) {
        return;
    }
    if (length > PQW_BOUND_MAX_BYTES) {
        column->bounds_abandoned = true;
        column->has_bounds = false;
        return;
    }
    if (below) store_bound(column->bound_min, &column->bound_min_length, data, length);
    if (above) store_bound(column->bound_max, &column->bound_max_length, data, length);
    column->has_bounds = true;
}

static void append_plain_bytes(pqw_column_state *column, const pqw_value *values, size_t stride, uint32_t count)
{
    uint8_t *out = column->page + column->length;
    for (uint32_t i = 0; i < count; i++) {
        const pqw_bytes *value = &values[(size_t)i * stride].bytes;
        pqw_store_le32(out, value->length);
        out += BYTE_ARRAY_LENGTH_BYTES;
        if (value->length > 0) {
            memcpy(out, value->data, value->length);
            out += value->length;
        }
        merge_bytes_bound(column, value->data, value->length);
    }
    column->length = (size_t)(out - column->page);
}

static uint32_t hash_bytes(const uint8_t *data, uint32_t length)
{
    uint32_t hash = HASH_OFFSET ^ length;
    uint32_t head = length < HASH_SAMPLE_BYTES ? length : HASH_SAMPLE_BYTES;
    for (uint32_t i = 0; i < head; i++) {
        hash = (hash ^ data[i]) * HASH_PRIME;
    }
    if (length > HASH_SAMPLE_BYTES) {
        const uint8_t *tail = data + length - HASH_SAMPLE_BYTES;
        for (uint32_t i = 0; i < HASH_SAMPLE_BYTES; i++) {
            hash = (hash ^ tail[i]) * HASH_PRIME;
        }
    }
    return hash ^ (hash >> 15);
}

static bool dictionary_entry_equals(const pqw_column_state *column, uint32_t entry, const pqw_bytes *value)
{
    const uint8_t *stored = column->dictionary + column->dictionary_offsets[entry];
    return pqw_load_le32(stored) == value->length
        && (value->length == 0 || memcmp(stored + BYTE_ARRAY_LENGTH_BYTES, value->data, value->length) == 0);
}

static bool dictionary_index(pqw_column_state *column, const pqw_bytes *value, uint16_t *index)
{
    if (column->dictionary_entries > 0 && dictionary_entry_equals(column, column->last_entry, value)) {
        *index = (uint16_t)column->last_entry;
        return true;
    }
    uint32_t slot = hash_bytes(value->data, value->length) & column->dictionary_slot_mask;
    for (;;) {
        uint32_t stored = column->dictionary_slots[slot];
        if (stored == 0) {
            break;
        }
        if (dictionary_entry_equals(column, stored - 1u, value)) {
            column->last_entry = stored - 1u;
            *index = (uint16_t)column->last_entry;
            return true;
        }
        slot = (slot + 1u) & column->dictionary_slot_mask;
    }
    size_t needed = (size_t)BYTE_ARRAY_LENGTH_BYTES + value->length;
    if (column->dictionary_entries == column->dictionary_limit
        || needed > column->dictionary_capacity - column->dictionary_length) {
        return false;
    }
    uint32_t entry = column->dictionary_entries++;
    uint8_t *out = column->dictionary + column->dictionary_length;
    pqw_store_le32(out, value->length);
    if (value->length > 0) {
        memcpy(out + BYTE_ARRAY_LENGTH_BYTES, value->data, value->length);
    }
    column->dictionary_offsets[entry] = (uint32_t)column->dictionary_length;
    column->dictionary_length += needed;
    column->dictionary_slots[slot] = (uint16_t)(entry + 1u);
    column->last_entry = entry;
    *index = (uint16_t)entry;
    return true;
}

static void commit_dictionary_bounds(pqw_column_state *column, uint32_t count)
{
    const uint16_t *indices = column->dictionary_indices + column->count;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t entry = indices[i];
        if (entry >= column->bounded_entries) {
            const uint8_t *stored = column->dictionary + column->dictionary_offsets[entry];
            merge_bytes_bound(column, stored + BYTE_ARRAY_LENGTH_BYTES, pqw_load_le32(stored));
            column->bounded_entries = entry + 1u;
        }
    }
}

static uint32_t reserve_dictionary(pqw_column_state *column, const pqw_value *values, const uint8_t *present,
                                   size_t stride, uint32_t count)
{
    uint16_t *out = column->dictionary_indices + column->count;
    uint64_t plain_bytes = 0;
    for (uint32_t i = 0; i < count; i++) {
        size_t position = (size_t)i * stride;
        if (present && !present[position]) {
            continue;
        }
        const pqw_bytes *value = &values[position].bytes;
        if (!dictionary_index(column, value, out)) {
            column->plain_bytes += plain_bytes;
            return i;
        }
        out++;
        plain_bytes += (uint64_t)BYTE_ARRAY_LENGTH_BYTES + value->length;
    }
    column->plain_bytes += plain_bytes;
    return count;
}

static uint32_t reserve_plain_bytes(const pqw_column_state *column, const pqw_value *values, const uint8_t *present,
                                    size_t stride, uint32_t count)
{
    size_t room = column->capacity - column->length;
    for (uint32_t i = 0; i < count; i++) {
        size_t position = (size_t)i * stride;
        if (present && !present[position]) {
            continue;
        }
        size_t needed = (size_t)BYTE_ARRAY_LENGTH_BYTES + values[position].bytes.length;
        if (needed > room) {
            return i;
        }
        room -= needed;
    }
    return count;
}

uint32_t pqw_column_reserve(pqw_column_state *column, const pqw_value *values, const uint8_t *present, size_t stride,
                            uint32_t count)
{
    if (column->dictionary_active) {
        return reserve_dictionary(column, values, present, stride, count);
    }
    return reserve_plain_bytes(column, values, present, stride, count);
}

static void append_plain(pqw_column_state *column, const pqw_value *values, size_t stride, uint32_t count)
{
    uint8_t *page = column->page + (size_t)column->count * column->width;
    if (column->width == 4) {
        uint32_t *out = (uint32_t *)(void *)page;
        for (uint32_t i = 0; i < count; i++) {
            out[i] = bits32(&values[(size_t)i * stride]);
        }
    } else {
        uint64_t *out = (uint64_t *)(void *)page;
        for (uint32_t i = 0; i < count; i++) {
            out[i] = bits64(&values[(size_t)i * stride]);
        }
    }
}

static void append_split4(pqw_column_state *column, const pqw_value *values, size_t stride, uint32_t count)
{
    size_t limit = column->value_limit;
    uint8_t *s0 = column->page + column->count;
    uint8_t *s1 = s0 + limit;
    uint8_t *s2 = s1 + limit;
    uint8_t *s3 = s2 + limit;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t bits = bits32(&values[(size_t)i * stride]);
        s0[i] = (uint8_t)bits;
        s1[i] = (uint8_t)(bits >> 8);
        s2[i] = (uint8_t)(bits >> 16);
        s3[i] = (uint8_t)(bits >> 24);
    }
}

static void append_split8(pqw_column_state *column, const pqw_value *values, size_t stride, uint32_t count)
{
    size_t limit = column->value_limit;
    uint8_t *base = column->page + column->count;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t bits = bits64(&values[(size_t)i * stride]);
        uint32_t low = (uint32_t)bits;
        uint32_t high = (uint32_t)(bits >> 32);
        base[i] = (uint8_t)low;
        base[limit + i] = (uint8_t)(low >> 8);
        base[2 * limit + i] = (uint8_t)(low >> 16);
        base[3 * limit + i] = (uint8_t)(low >> 24);
        base[4 * limit + i] = (uint8_t)high;
        base[5 * limit + i] = (uint8_t)(high >> 8);
        base[6 * limit + i] = (uint8_t)(high >> 16);
        base[7 * limit + i] = (uint8_t)(high >> 24);
    }
}

static inline __attribute__((always_inline)) void pack_fixed(const uint32_t *in, uint8_t *out, unsigned width)
{
    uint32_t words[PQW_DELTA_MINIBLOCK_VALUES];
#pragma GCC unroll 32
    for (unsigned word = 0; word < width; word++) {
        words[word] = 0;
    }
#pragma GCC unroll 32
    for (unsigned i = 0; i < PQW_DELTA_MINIBLOCK_VALUES; i++) {
        unsigned bit = i * width;
        unsigned word = bit >> 5;
        unsigned shift = bit & 31u;
        words[word] |= in[i] << shift;
        if (shift + width > 32) {
            words[word + 1] |= in[i] >> (32 - shift);
        }
    }
#pragma GCC unroll 32
    for (unsigned word = 0; word < width; word++) {
        pqw_store32(out + 4 * word, words[word]);
    }
}

#define PACK_CASE(width) \
    case width:          \
        pack_fixed(in, out, width); \
        break;

static size_t pack32(const uint32_t *in, unsigned width, uint8_t *out)
{
    switch (width) {
    PACK_CASE(1) PACK_CASE(2) PACK_CASE(3) PACK_CASE(4) PACK_CASE(5) PACK_CASE(6) PACK_CASE(7) PACK_CASE(8)
    PACK_CASE(9) PACK_CASE(10) PACK_CASE(11) PACK_CASE(12) PACK_CASE(13) PACK_CASE(14) PACK_CASE(15) PACK_CASE(16)
    PACK_CASE(17) PACK_CASE(18) PACK_CASE(19) PACK_CASE(20) PACK_CASE(21) PACK_CASE(22) PACK_CASE(23) PACK_CASE(24)
    PACK_CASE(25) PACK_CASE(26) PACK_CASE(27) PACK_CASE(28) PACK_CASE(29) PACK_CASE(30) PACK_CASE(31) PACK_CASE(32)
    default:
        break;
    }
    return (size_t)width * 4;
}

static size_t pack64(const uint64_t *in, unsigned width, uint8_t *out)
{
    uint32_t words[2 * PQW_DELTA_MINIBLOCK_VALUES];
    uint64_t accumulator = 0;
    unsigned bits = 0;
    unsigned word = 0;
    for (unsigned i = 0; i < PQW_DELTA_MINIBLOCK_VALUES; i++) {
        accumulator |= (uint64_t)(uint32_t)in[i] << bits;
        words[word++] = (uint32_t)accumulator;
        accumulator >>= 32;
        accumulator |= (in[i] >> 32) << bits;
        bits += width - 32;
        if (bits >= 32) {
            words[word++] = (uint32_t)accumulator;
            accumulator >>= 32;
            bits -= 32;
        }
    }
    memcpy(out, words, (size_t)width * 4);
    return (size_t)width * 4;
}

static uint8_t *delta_block_header(pqw_column_state *column, int64_t min, uint8_t **widths)
{
    uint8_t *out = column->page + PQW_DELTA_HEADER_MAX + column->length;
    size_t position = pqw_put_varint(out, pqw_zigzag(min));
    *widths = out + position;
    return out + position + PQW_DELTA_MINIBLOCKS;
}

static void delta_flush32(pqw_column_state *column)
{
    uint32_t count = column->block_count;
    if (count == 0) {
        return;
    }
    const int32_t *block = column->block;
    int32_t min = block[0];
    for (uint32_t i = 1; i < count; i++) {
        if (block[i] < min) min = block[i];
    }
    uint8_t *widths;
    uint8_t *start = delta_block_header(column, min, &widths);
    uint8_t *out = start;
    uint32_t adjusted[PQW_DELTA_MINIBLOCK_VALUES];
    for (uint32_t miniblock = 0; miniblock < PQW_DELTA_MINIBLOCKS; miniblock++) {
        uint32_t first = miniblock * PQW_DELTA_MINIBLOCK_VALUES;
        if (first >= count) {
            widths[miniblock] = 0;
            continue;
        }
        uint32_t values = count - first < PQW_DELTA_MINIBLOCK_VALUES ? count - first : PQW_DELTA_MINIBLOCK_VALUES;
        uint32_t combined = 0;
        for (uint32_t i = 0; i < values; i++) {
            adjusted[i] = (uint32_t)block[first + i] - (uint32_t)min;
            combined |= adjusted[i];
        }
        for (uint32_t i = values; i < PQW_DELTA_MINIBLOCK_VALUES; i++) {
            adjusted[i] = 0;
        }
        unsigned width = pqw_bit_width(combined);
        widths[miniblock] = (uint8_t)width;
        if (width > 0) {
            out += pack32(adjusted, width, out);
        }
    }
    column->length = (size_t)(out - column->page) - PQW_DELTA_HEADER_MAX;
    column->block_count = 0;
}

static void delta_flush64(pqw_column_state *column)
{
    uint32_t count = column->block_count;
    if (count == 0) {
        return;
    }
    const int64_t *block = column->block;
    int64_t min = block[0];
    int64_t max = block[0];
    for (uint32_t i = 1; i < count; i++) {
        if (block[i] < min) min = block[i];
        if (block[i] > max) max = block[i];
    }
    uint8_t *widths;
    uint8_t *out = delta_block_header(column, min, &widths);
    uint32_t narrow[PQW_DELTA_MINIBLOCK_VALUES];
    if ((uint64_t)max - (uint64_t)min <= UINT32_MAX) {
        uint32_t base = (uint32_t)(uint64_t)min;
        for (uint32_t miniblock = 0; miniblock < PQW_DELTA_MINIBLOCKS; miniblock++) {
            uint32_t first = miniblock * PQW_DELTA_MINIBLOCK_VALUES;
            if (first >= count) {
                widths[miniblock] = 0;
                continue;
            }
            uint32_t values = count - first < PQW_DELTA_MINIBLOCK_VALUES ? count - first : PQW_DELTA_MINIBLOCK_VALUES;
            uint32_t combined = 0;
            for (uint32_t i = 0; i < values; i++) {
                narrow[i] = (uint32_t)(uint64_t)block[first + i] - base;
                combined |= narrow[i];
            }
            for (uint32_t i = values; i < PQW_DELTA_MINIBLOCK_VALUES; i++) {
                narrow[i] = 0;
            }
            unsigned width = pqw_bit_width(combined);
            widths[miniblock] = (uint8_t)width;
            if (width > 0) {
                out += pack32(narrow, width, out);
            }
        }
        column->length = (size_t)(out - column->page) - PQW_DELTA_HEADER_MAX;
        column->block_count = 0;
        return;
    }
    uint64_t adjusted[PQW_DELTA_MINIBLOCK_VALUES];
    for (uint32_t miniblock = 0; miniblock < PQW_DELTA_MINIBLOCKS; miniblock++) {
        uint32_t first = miniblock * PQW_DELTA_MINIBLOCK_VALUES;
        if (first >= count) {
            widths[miniblock] = 0;
            continue;
        }
        uint32_t values = count - first < PQW_DELTA_MINIBLOCK_VALUES ? count - first : PQW_DELTA_MINIBLOCK_VALUES;
        uint64_t combined = 0;
        for (uint32_t i = 0; i < values; i++) {
            adjusted[i] = (uint64_t)block[first + i] - (uint64_t)min;
            combined |= adjusted[i];
        }
        for (uint32_t i = values; i < PQW_DELTA_MINIBLOCK_VALUES; i++) {
            adjusted[i] = 0;
        }
        unsigned width = pqw_bit_width(combined);
        widths[miniblock] = (uint8_t)width;
        if (width == 0) {
            continue;
        }
        if (width <= 32) {
            for (uint32_t i = 0; i < PQW_DELTA_MINIBLOCK_VALUES; i++) {
                narrow[i] = (uint32_t)adjusted[i];
            }
            out += pack32(narrow, width, out);
        } else {
            out += pack64(adjusted, width, out);
        }
    }
    column->length = (size_t)(out - column->page) - PQW_DELTA_HEADER_MAX;
    column->block_count = 0;
}

static void append_delta32(pqw_column_state *column, const pqw_value *values, size_t stride, uint32_t count)
{
    int32_t *block = column->block;
    uint32_t used = column->block_count;
    uint32_t previous = (uint32_t)column->previous;
    uint32_t i = 0;
    if (column->count == 0) {
        column->first = values[0].i32;
        previous = (uint32_t)values[0].i32;
        i = 1;
    }
    for (; i < count; i++) {
        uint32_t current = (uint32_t)values[(size_t)i * stride].i32;
        block[used++] = (int32_t)(current - previous);
        previous = current;
        if (used == PQW_DELTA_BLOCK_VALUES) {
            column->block_count = used;
            delta_flush32(column);
            used = 0;
        }
    }
    column->block_count = used;
    column->previous = (int32_t)previous;
}

static void append_delta64(pqw_column_state *column, const pqw_value *values, size_t stride, uint32_t count)
{
    int64_t *block = column->block;
    uint32_t used = column->block_count;
    uint64_t previous = (uint64_t)column->previous;
    uint32_t i = 0;
    if (column->count == 0) {
        column->first = values[0].i64;
        previous = (uint64_t)values[0].i64;
        i = 1;
    }
    for (; i < count; i++) {
        uint64_t current = (uint64_t)values[(size_t)i * stride].i64;
        block[used++] = (int64_t)(current - previous);
        previous = current;
        if (used == PQW_DELTA_BLOCK_VALUES) {
            column->block_count = used;
            delta_flush64(column);
            used = 0;
        }
    }
    column->block_count = used;
    column->previous = (int64_t)previous;
}

static pqw_page delta_finish(pqw_column_state *column)
{
    if (column->type == PQW_INT32) {
        delta_flush32(column);
    } else {
        delta_flush64(column);
    }
    uint8_t header[PQW_DELTA_HEADER_MAX];
    size_t length = pqw_put_varint(header, PQW_DELTA_BLOCK_VALUES);
    length += pqw_put_varint(header + length, PQW_DELTA_MINIBLOCKS);
    length += pqw_put_varint(header + length, column->count);
    length += pqw_put_varint(header + length, pqw_zigzag(column->first));
    uint8_t *start = column->page + PQW_DELTA_HEADER_MAX - length;
    memcpy(start, header, length);
    return (pqw_page){ start, length + column->length, column->count };
}

static void close_literal_run(uint8_t *out, size_t header, uint32_t groups)
{
    if (groups > 0) {
        out[header] = (uint8_t)((groups << 1) | 1u);
    }
}

static size_t pack_dictionary_group(uint8_t *out, const uint16_t *indices, uint32_t available, unsigned width)
{
    uint16_t group[DICTIONARY_GROUP_VALUES] = { 0 };
    uint32_t values = available < DICTIONARY_GROUP_VALUES ? available : DICTIONARY_GROUP_VALUES;
    memcpy(group, indices, (size_t)values * sizeof(group[0]));
    uint32_t accumulator = 0;
    unsigned bits = 0;
    size_t written = 0;
    for (uint32_t i = 0; i < DICTIONARY_GROUP_VALUES; i++) {
        accumulator |= (uint32_t)group[i] << bits;
        bits += width;
        while (bits >= 8u) {
            out[written++] = (uint8_t)accumulator;
            accumulator >>= 8;
            bits -= 8u;
        }
    }
    return written;
}

static pqw_page dictionary_finish(pqw_column_state *column)
{
    uint8_t *out = column->page;
    const uint16_t *indices = column->dictionary_indices;
    uint32_t count = column->count;
    unsigned width = pqw_bit_width(column->dictionary_entries - 1u);
    if (width == 0) {
        width = 1;
    }
    size_t position = 0;
    out[position++] = (uint8_t)width;
    size_t literal_header = 0;
    uint32_t literal_groups = 0;
    uint32_t i = 0;
    while (i < count) {
        uint16_t value = indices[i];
        uint32_t run = 1;
        uint32_t remaining = count - i;
        uint32_t probe = remaining < DICTIONARY_MIN_RUN ? remaining : DICTIONARY_MIN_RUN;
        while (run < probe && indices[i + run] == value) {
            run++;
        }
        if (run == DICTIONARY_MIN_RUN) {
            while (run < remaining && indices[i + run] == value) {
                run++;
            }
            close_literal_run(out, literal_header, literal_groups);
            literal_groups = 0;
            position += pqw_put_varint(out + position, (uint64_t)run << 1);
            out[position++] = (uint8_t)value;
            if (width > 8u) {
                out[position++] = (uint8_t)(value >> 8);
            }
            i += run;
            continue;
        }
        if (literal_groups == DICTIONARY_MAX_LITERAL_GROUPS) {
            close_literal_run(out, literal_header, literal_groups);
            literal_groups = 0;
        }
        if (literal_groups == 0) {
            literal_header = position++;
        }
        position += pack_dictionary_group(out + position, indices + i, remaining, width);
        literal_groups++;
        i += remaining < DICTIONARY_GROUP_VALUES ? remaining : DICTIONARY_GROUP_VALUES;
    }
    close_literal_run(out, literal_header, literal_groups);
    column->length = position;
    return (pqw_page){ out, position, count };
}

static pqw_page byte_stream_split_finish(pqw_column_state *column)
{
    for (uint8_t stream = 1; stream < column->width; stream++) {
        pqw_move_down(column->page + (size_t)stream * column->count,
                      column->page + (size_t)stream * column->value_limit,
                      column->count);
    }
    return (pqw_page){ column->page, (size_t)column->count * column->width, column->count };
}

static size_t level_row_limit(size_t capacity)
{
    size_t limit = capacity / PAGE_BYTES_PER_LEVEL;
    return limit > INT32_MAX ? INT32_MAX : limit;
}

static size_t level_bitmap_bytes(size_t levels)
{
    return (levels + 7u) / 8u;
}

static size_t align_page(size_t value)
{
    return (value + PAGE_ALIGNMENT - 1u) & ~(size_t)(PAGE_ALIGNMENT - 1u);
}

static size_t level_prefix_bytes(size_t capacity)
{
    size_t bitmap = level_bitmap_bytes(level_row_limit(capacity));
    return align_page(LEVEL_LENGTH_BYTES + bitmap + bitmap / LEVEL_LITERAL_RUN_BYTES + LEVEL_SLACK_BYTES);
}

size_t pqw_column_level_bytes(const pqw_column *spec, size_t capacity)
{
    return spec->optional ? level_prefix_bytes(capacity) : 0;
}

static uint32_t dictionary_entry_limit(size_t capacity)
{
    size_t limit = capacity / DICTIONARY_ENTRY_DIVISOR;
    if (limit > DICTIONARY_MAX_ENTRIES) {
        limit = DICTIONARY_MAX_ENTRIES;
    }
    uint32_t entries = 1;
    while ((size_t)entries * 2u <= limit) {
        entries *= 2u;
    }
    return entries;
}

static size_t dictionary_bytes_capacity(size_t capacity)
{
    return capacity / 2u;
}

static size_t dictionary_storage_bytes(size_t capacity)
{
    size_t entries = dictionary_entry_limit(capacity);
    return align_page(dictionary_bytes_capacity(capacity)) + align_page(entries * sizeof(uint32_t))
        + align_page(2u * entries * sizeof(uint16_t));
}

static size_t byte_array_extra_bytes(const pqw_column *spec, size_t capacity)
{
    if (spec->type != PQW_BYTE_ARRAY) {
        return 0;
    }
    size_t bounds = 2u * PQW_BOUND_MAX_BYTES;
    return spec->encoding == PQW_RLE_DICTIONARY ? bounds + dictionary_storage_bytes(capacity) : bounds;
}

size_t pqw_column_page_bytes(const pqw_column *spec, size_t capacity)
{
    size_t bitmap = spec->optional ? align_page(level_bitmap_bytes(level_row_limit(capacity))) : 0;
    return bitmap + pqw_column_level_bytes(spec, capacity) + align_page(capacity) + byte_array_extra_bytes(spec, capacity);
}

size_t pqw_column_max_value_bytes(const pqw_column *spec, size_t capacity)
{
    if (spec->type != PQW_BYTE_ARRAY) {
        return 0;
    }
    size_t room = spec->encoding == PQW_RLE_DICTIONARY ? dictionary_bytes_capacity(capacity) : capacity;
    return room - BYTE_ARRAY_LENGTH_BYTES;
}

static void dictionary_clear(pqw_column_state *column)
{
    if (column->dictionary_entries > 0) {
        memset(column->dictionary_slots, 0, ((size_t)column->dictionary_slot_mask + 1u) * sizeof(uint16_t));
    }
    column->dictionary_entries = 0;
    column->dictionary_length = 0;
    column->plain_bytes = 0;
    column->last_entry = 0;
    column->bounded_entries = 0;
}

static void init_byte_array(pqw_column_state *column, const pqw_column *spec, size_t capacity)
{
    uint8_t *extra = column->page + align_page(capacity);
    column->bound_min = extra;
    column->bound_max = extra + PQW_BOUND_MAX_BYTES;
    extra += 2u * PQW_BOUND_MAX_BYTES;
    if (spec->encoding != PQW_RLE_DICTIONARY) {
        return;
    }
    uint32_t entries = dictionary_entry_limit(capacity);
    column->dictionary_capacity = dictionary_bytes_capacity(capacity);
    column->dictionary_limit = entries;
    column->dictionary = extra;
    extra += align_page(column->dictionary_capacity);
    column->dictionary_offsets = (uint32_t *)(void *)extra;
    extra += align_page((size_t)entries * sizeof(uint32_t));
    column->dictionary_slots = (uint16_t *)(void *)extra;
    column->dictionary_slot_mask = 2u * entries - 1u;
    column->dictionary_indices = (uint16_t *)(void *)(column->page + DICTIONARY_INDEX_HEADROOM);
    column->dictionary_active = true;
    column->value_limit = (uint32_t)((capacity - DICTIONARY_PAGE_SLACK) / sizeof(uint16_t));
    memset(column->dictionary_slots, 0, 2u * (size_t)entries * sizeof(uint16_t));
}

static void levels_mark(uint8_t *defined, uint32_t first, uint32_t count)
{
    uint32_t end = first + count;
    uint32_t bit = first;
    while (bit < end && (bit & 7u) != 0) {
        defined[bit >> 3] |= (uint8_t)(1u << (bit & 7u));
        bit++;
    }
    if (end - bit >= 8u) {
        size_t bytes = (end - bit) >> 3;
        memset(defined + (bit >> 3), 0xFF, bytes);
        bit += (uint32_t)bytes * 8u;
    }
    while (bit < end) {
        defined[bit >> 3] |= (uint8_t)(1u << (bit & 7u));
        bit++;
    }
}

static size_t levels_emit_literal(uint8_t *out, const uint8_t *defined, size_t first, size_t end)
{
    if (first == end) {
        return 0;
    }
    size_t written = pqw_put_varint(out, ((uint64_t)(end - first) << 1) | 1u);
    memcpy(out + written, defined + first, end - first);
    return written + (end - first);
}

static size_t levels_encode(const uint8_t *defined, uint32_t count, uint8_t *out)
{
    size_t bytes = level_bitmap_bytes(count);
    uint8_t last_mask = (count & 7u) ? (uint8_t)((1u << (count & 7u)) - 1u) : 0xFFu;
    size_t written = 0;
    size_t literal_start = 0;
    size_t i = 0;
    while (i < bytes) {
        uint8_t mask = i + 1u == bytes ? last_mask : 0xFFu;
        uint8_t current = defined[i] & mask;
        bool uniform = current == 0 || current == mask;
        if (!uniform) {
            i++;
            continue;
        }
        bool set = current != 0;
        size_t j = i + 1u;
        while (j < bytes) {
            uint8_t next_mask = j + 1u == bytes ? last_mask : 0xFFu;
            if ((defined[j] & next_mask) != (set ? next_mask : 0u)) {
                break;
            }
            j++;
        }
        if (j - i < LEVEL_MIN_RLE_BYTES) {
            i = j;
            continue;
        }
        written += levels_emit_literal(out + written, defined, literal_start, i);
        uint64_t run_values = j == bytes ? (uint64_t)count - (uint64_t)i * 8u : (uint64_t)(j - i) * 8u;
        written += pqw_put_varint(out + written, run_values << 1);
        out[written++] = set ? 1u : 0u;
        i = j;
        literal_start = j;
    }
    written += levels_emit_literal(out + written, defined, literal_start, bytes);
    return written;
}

size_t pqw_column_block_bytes(const pqw_column *spec)
{
    if (spec->encoding != PQW_DELTA_BINARY_PACKED) {
        return 0;
    }
    return PQW_DELTA_BLOCK_VALUES * (spec->type == PQW_INT32 ? sizeof(int32_t) : sizeof(int64_t));
}

void pqw_column_init(pqw_column_state *column, const pqw_column *spec, uint8_t *storage, size_t capacity, void *block)
{
    memset(column, 0, sizeof(*column));
    uint8_t *page = storage;
    if (spec->optional) {
        size_t bitmap = level_bitmap_bytes(level_row_limit(capacity));
        memset(storage, 0, bitmap);
        column->defined = storage;
        column->level_prefix = storage + align_page(bitmap);
        page = column->level_prefix + level_prefix_bytes(capacity);
        column->level_limit = (uint32_t)level_row_limit(capacity);
    }
    column->type = spec->type;
    column->encoding = spec->encoding;
    column->codec = spec->codec;
    column->width = type_width(spec->type);
    column->page = page;
    column->capacity = capacity;
    column->block = block;
    size_t limit = capacity / column->width;
    column->value_limit = limit > INT32_MAX ? INT32_MAX : (uint32_t)limit;
    if (spec->type == PQW_BYTE_ARRAY) {
        init_byte_array(column, spec, capacity);
    }
}

static uint32_t value_room(const pqw_column_state *column)
{
    if (column->type == PQW_BYTE_ARRAY) {
        if (column->dictionary_active) {
            return column->value_limit - column->count;
        }
        return (uint32_t)((column->capacity - column->length) / BYTE_ARRAY_LENGTH_BYTES);
    }
    if (column->encoding != PQW_DELTA_BINARY_PACKED) {
        return column->value_limit - column->count;
    }
    size_t worst = delta_worst_block(column->type);
    size_t reserved = PQW_DELTA_HEADER_MAX + column->length + worst;
    if (reserved > column->capacity) {
        return 0;
    }
    size_t room = (PQW_DELTA_BLOCK_VALUES - column->block_count)
        + (column->capacity - reserved) / worst * PQW_DELTA_BLOCK_VALUES
        + (column->count == 0 ? 1 : 0);
    size_t limit = (size_t)INT32_MAX - column->count;
    return (uint32_t)(room < limit ? room : limit);
}

uint32_t pqw_column_room(const pqw_column_state *column)
{
    uint32_t room = value_room(column);
    if (column->defined) {
        uint32_t level_room = column->level_limit - column->level_count;
        if (level_room < room) room = level_room;
    }
    return room;
}

static void append_values(pqw_column_state *column, const pqw_value *values, size_t stride, uint32_t count)
{
    if (column->type == PQW_BYTE_ARRAY) {
        if (column->dictionary_active) {
            commit_dictionary_bounds(column, count);
        } else {
            append_plain_bytes(column, values, stride, count);
        }
        column->count += count;
        return;
    }
    update_bounds(column, values, stride, count);
    switch (column->encoding) {
    case PQW_PLAIN:
        append_plain(column, values, stride, count);
        break;
    case PQW_BYTE_STREAM_SPLIT:
        if (column->width == 4) {
            append_split4(column, values, stride, count);
        } else {
            append_split8(column, values, stride, count);
        }
        break;
    case PQW_DELTA_BINARY_PACKED:
        if (column->type == PQW_INT32) {
            append_delta32(column, values, stride, count);
        } else {
            append_delta64(column, values, stride, count);
        }
        break;
    case PQW_RLE_DICTIONARY:
        break;
    }
    column->count += count;
}

void pqw_column_append(pqw_column_state *column, const pqw_value *values, const uint8_t *present, size_t stride,
                       uint32_t count)
{
    if (count == 0) {
        return;
    }
    if (!column->defined) {
        append_values(column, values, stride, count);
        return;
    }
    if (!present) {
        levels_mark(column->defined, column->level_count, count);
        append_values(column, values, stride, count);
        column->level_count += count;
        return;
    }
    uint32_t i = 0;
    while (i < count) {
        if (!present[(size_t)i * stride]) {
            column->null_count++;
            i++;
            continue;
        }
        uint32_t end = i + 1u;
        while (end < count && present[(size_t)end * stride]) {
            end++;
        }
        levels_mark(column->defined, column->level_count + i, end - i);
        append_values(column, values + (size_t)i * stride, stride, end - i);
        i = end;
    }
    column->level_count += count;
}

static bool dictionary_page_used(const pqw_column_state *column)
{
    return column->dictionary_active && column->count > 0;
}

pqw_encoding pqw_column_page_encoding(const pqw_column_state *column)
{
    if (column->type == PQW_BYTE_ARRAY) {
        return dictionary_page_used(column) ? PQW_RLE_DICTIONARY : PQW_PLAIN;
    }
    return column->encoding;
}

pqw_page pqw_column_dictionary_page(const pqw_column_state *column)
{
    if (!dictionary_page_used(column)) {
        return (pqw_page){ NULL, 0, 0 };
    }
    return (pqw_page){ column->dictionary, column->dictionary_length, column->dictionary_entries };
}

static pqw_page finish_values(pqw_column_state *column)
{
    if (column->type == PQW_BYTE_ARRAY) {
        if (dictionary_page_used(column)) {
            return dictionary_finish(column);
        }
        return (pqw_page){ column->page, column->length, column->count };
    }
    switch (column->encoding) {
    case PQW_DELTA_BINARY_PACKED:
        return delta_finish(column);
    case PQW_BYTE_STREAM_SPLIT:
        return byte_stream_split_finish(column);
    case PQW_PLAIN:
    case PQW_RLE_DICTIONARY:
        break;
    }
    return (pqw_page){ column->page, (size_t)column->count * column->width, column->count };
}

pqw_page pqw_column_finish(pqw_column_state *column)
{
    pqw_page page = finish_values(column);
    if (!column->defined) {
        return page;
    }
    size_t encoded = levels_encode(column->defined, column->level_count, column->level_prefix + LEVEL_LENGTH_BYTES);
    pqw_store_le32(column->level_prefix, (uint32_t)encoded);
    size_t prefix = LEVEL_LENGTH_BYTES + encoded;
    uint8_t *start = (uint8_t *)page.data - prefix;
    memmove(start, column->level_prefix, prefix);
    return (pqw_page){ start, prefix + page.length, column->level_count };
}

static void choose_next_byte_array_mode(pqw_column_state *column)
{
    if (!column->dictionary) {
        return;
    }
    if (column->dictionary_active) {
        uint64_t encoded = (uint64_t)column->dictionary_length + column->length;
        bool worthwhile = encoded * DICTIONARY_GAIN_DENOMINATOR < column->plain_bytes * DICTIONARY_GAIN_NUMERATOR;
        dictionary_clear(column);
        if (!worthwhile && column->count > 0) {
            column->dictionary_active = false;
            column->plain_groups_left = DICTIONARY_PLAIN_GROUPS;
        }
        return;
    }
    if (--column->plain_groups_left == 0) {
        column->dictionary_active = true;
    }
}

void pqw_column_reset(pqw_column_state *column)
{
    if (column->type == PQW_BYTE_ARRAY) {
        choose_next_byte_array_mode(column);
        column->bounds_abandoned = false;
    }
    column->length = 0;
    column->count = 0;
    column->block_count = 0;
    column->has_bounds = false;
    if (column->defined) {
        memset(column->defined, 0, level_bitmap_bytes(column->level_count));
    }
    column->level_count = 0;
    column->null_count = 0;
}

static size_t worst_level_bytes(uint32_t levels)
{
    size_t bitmap = level_bitmap_bytes(levels);
    return LEVEL_LENGTH_BYTES + bitmap + bitmap / LEVEL_LITERAL_RUN_BYTES + LEVEL_SLACK_BYTES;
}

static size_t worst_value_bytes(const pqw_column_state *column, uint32_t added)
{
    if (column->encoding == PQW_DELTA_BINARY_PACKED) {
        size_t blocks = ((size_t)column->block_count + added) / PQW_DELTA_BLOCK_VALUES + 1u;
        return PQW_DELTA_HEADER_MAX + column->length + blocks * delta_worst_block(column->type);
    }
    return ((size_t)column->count + added) * column->width;
}

static size_t worst_byte_array_bytes(const pqw_column_state *column, const pqw_value *values, const uint8_t *present,
                                     size_t stride, uint32_t count)
{
    size_t bytes = column->dictionary_active
        ? column->dictionary_length + 2u * (size_t)column->count + DICTIONARY_PAGE_SLACK
        : column->length;
    for (uint32_t i = 0; i < count; i++) {
        size_t position = (size_t)i * stride;
        if (!present || present[position]) {
            bytes += (size_t)BYTE_ARRAY_LENGTH_BYTES + values[position].bytes.length + sizeof(uint16_t);
        }
    }
    return bytes;
}

size_t pqw_column_worst_bytes(const pqw_column_state *column, const pqw_value *values, const uint8_t *present,
                              size_t stride, uint32_t count)
{
    size_t bytes = column->type == PQW_BYTE_ARRAY
        ? worst_byte_array_bytes(column, values, present, stride, count)
        : worst_value_bytes(column, count);
    if (column->defined) {
        bytes += worst_level_bytes(column->level_count + count);
    }
    if (column->codec == PQW_SNAPPY) {
        bytes += bytes / 6u;
    }
    return bytes + COLUMN_WORST_OVERHEAD;
}

bool pqw_column_bound(const pqw_column_state *column, bool upper, uint8_t out[PQW_BOUND_MAX_BYTES], size_t *length)
{
    if (!column->has_bounds) {
        return false;
    }
    int64_t key = upper ? column->max_key : column->min_key;
    switch (column->type) {
    case PQW_INT32:
        pqw_store_le32(out, (uint32_t)(int32_t)key);
        *length = 4;
        return true;
    case PQW_INT64:
        pqw_store_le64(out, (uint64_t)key);
        *length = 8;
        return true;
    case PQW_FLOAT: {
        uint32_t bits = (uint32_t)float_key((uint32_t)(int32_t)key);
        if ((bits & FLOAT_ORDER_MASK) == 0) bits = upper ? 0 : UINT32_C(0x80000000);
        pqw_store_le32(out, bits);
        *length = 4;
        return true;
    }
    case PQW_DOUBLE: {
        uint64_t bits = (uint64_t)double_key((uint64_t)key);
        if ((bits & DOUBLE_ORDER_MASK) == 0) bits = upper ? 0 : UINT64_C(0x8000000000000000);
        pqw_store_le64(out, bits);
        *length = 8;
        return true;
    }
    case PQW_BYTE_ARRAY:
        *length = upper ? column->bound_max_length : column->bound_min_length;
        if (*length > 0) {
            memcpy(out, upper ? column->bound_max : column->bound_min, *length);
        }
        return true;
    }
    return false;
}
