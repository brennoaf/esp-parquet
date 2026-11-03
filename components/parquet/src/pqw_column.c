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

static uint8_t type_width(pqw_type type)
{
    return type == PQW_INT32 || type == PQW_FLOAT ? 4 : 8;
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
    }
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

static pqw_page byte_stream_split_finish(pqw_column_state *column)
{
    for (uint8_t stream = 1; stream < column->width; stream++) {
        pqw_move_down(column->page + (size_t)stream * column->count,
                      column->page + (size_t)stream * column->value_limit,
                      column->count);
    }
    return (pqw_page){ column->page, (size_t)column->count * column->width, column->count };
}

size_t pqw_column_block_bytes(const pqw_column *spec)
{
    if (spec->encoding != PQW_DELTA_BINARY_PACKED) {
        return 0;
    }
    return PQW_DELTA_BLOCK_VALUES * (spec->type == PQW_INT32 ? sizeof(int32_t) : sizeof(int64_t));
}

void pqw_column_init(pqw_column_state *column, const pqw_column *spec, uint8_t *page, size_t capacity, void *block)
{
    memset(column, 0, sizeof(*column));
    column->type = spec->type;
    column->encoding = spec->encoding;
    column->codec = spec->codec;
    column->width = type_width(spec->type);
    column->page = page;
    column->capacity = capacity;
    column->block = block;
    size_t limit = capacity / column->width;
    column->value_limit = limit > INT32_MAX ? INT32_MAX : (uint32_t)limit;
}

uint32_t pqw_column_room(const pqw_column_state *column)
{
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

void pqw_column_append(pqw_column_state *column, const pqw_value *values, size_t stride, uint32_t count)
{
    if (count == 0) {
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
    }
    column->count += count;
}

pqw_page pqw_column_finish(pqw_column_state *column)
{
    switch (column->encoding) {
    case PQW_DELTA_BINARY_PACKED:
        return delta_finish(column);
    case PQW_BYTE_STREAM_SPLIT:
        return byte_stream_split_finish(column);
    case PQW_PLAIN:
        break;
    }
    return (pqw_page){ column->page, (size_t)column->count * column->width, column->count };
}

void pqw_column_reset(pqw_column_state *column)
{
    column->length = 0;
    column->count = 0;
    column->block_count = 0;
    column->has_bounds = false;
}

size_t pqw_column_bound(const pqw_column_state *column, bool upper, uint8_t out[8])
{
    if (!column->has_bounds) {
        return 0;
    }
    int64_t key = upper ? column->max_key : column->min_key;
    switch (column->type) {
    case PQW_INT32:
        pqw_store_le32(out, (uint32_t)(int32_t)key);
        return 4;
    case PQW_INT64:
        pqw_store_le64(out, (uint64_t)key);
        return 8;
    case PQW_FLOAT: {
        uint32_t bits = (uint32_t)float_key((uint32_t)(int32_t)key);
        if ((bits & FLOAT_ORDER_MASK) == 0) bits = upper ? 0 : UINT32_C(0x80000000);
        pqw_store_le32(out, bits);
        return 4;
    }
    case PQW_DOUBLE: {
        uint64_t bits = (uint64_t)double_key((uint64_t)key);
        if ((bits & DOUBLE_ORDER_MASK) == 0) bits = upper ? 0 : UINT64_C(0x8000000000000000);
        pqw_store_le64(out, bits);
        return 8;
    }
    }
    return 0;
}
