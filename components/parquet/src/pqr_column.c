#include <string.h>

#include "pqr_internal.h"
#include "pqr_reader.h"
#include "pqr_rle.h"

#define HEADER_WINDOW 256u
#define INDEX_BATCH 128u
#define DELTA_CHUNK 32u
#define PAGE_DATA 0
#define PAGE_INDEX 1
#define PAGE_DICTIONARY 2
#define PAGE_DATA_V2 3

typedef struct {
    int32_t type;
    int32_t uncompressed;
    int32_t compressed;
    int32_t num_values;
    int32_t encoding;
    int32_t definition_encoding;
    int32_t repetition_encoding;
    int32_t definition_length;
    int32_t repetition_length;
    bool is_compressed;
    bool has_data;
    bool has_data_v2;
    bool has_dictionary;
} page_header;

typedef struct {
    bool packed;
    pqr_rle rle;
    const uint8_t *data;
    size_t bit;
    size_t bit_end;
    unsigned width;
} level_decoder;

typedef struct {
    const uint8_t *pos;
    const uint8_t *end;
    uint32_t miniblocks;
    uint32_t per_miniblock;
    uint64_t remaining;
    bool started;
    uint64_t last;
    uint64_t first;
    uint64_t min_delta;
    uint8_t widths[PQR_MAX_MINIBLOCKS];
    uint32_t miniblock;
    uint32_t left;
    const uint8_t *data;
    uint32_t bit;
    unsigned width;
    uint32_t unpacked[DELTA_CHUNK];
    uint32_t unpacked_index;
    uint32_t unpacked_count;
} delta_decoder;

typedef enum {
    VALUES_PLAIN,
    VALUES_PLAIN_BOOLEAN,
    VALUES_PLAIN_BYTE_ARRAY,
    VALUES_PLAIN_FIXED_BYTES,
    VALUES_DICTIONARY,
    VALUES_RLE_BOOLEAN,
    VALUES_DELTA,
    VALUES_SPLIT,
    VALUES_ITEMS,
} value_kind;

struct pqr_column {
    const pqr_reader *reader;
    const pqr_column_info *info;
    const pqr_chunk_info *chunk;
    uint64_t position;
    uint64_t end;
    uint8_t *memory;
    size_t capacity;
    size_t dictionary_end;
    size_t width;
    bool has_dictionary;
    uint32_t dictionary_count;
    const uint8_t *dictionary_values;
    pqr_bytes *dictionary_items;
    uint32_t levels_left;
    level_decoder definition;
    level_decoder repetition;
    value_kind kind;
    const uint8_t *values;
    const uint8_t *values_end;
    size_t bit;
    pqr_rle indices;
    delta_decoder delta;
    const uint8_t *split_base;
    uint32_t split_count;
    uint32_t split_index;
    const pqr_bytes *items;
    uint32_t item_count;
    uint32_t item_index;
};

static void copy_chunks(uint8_t *out, const uint8_t *in, size_t length)
{
    for (size_t i = 0; i < length; i += 8) {
        pqr_store32(out + i, pqr_load32(in + i));
        pqr_store32(out + i + 4, pqr_load32(in + i + 4));
    }
}

static size_t align8(size_t value)
{
    return (value + 7u) & ~(size_t)7u;
}

static uint8_t *take(pqr_column *column, size_t *top, size_t size)
{
    size = align8(size);
    if (size > column->capacity - *top) {
        return NULL;
    }
    uint8_t *block = column->memory + *top;
    *top += size;
    return block;
}

static size_t physical_width(const pqr_column_info *info)
{
    switch (info->type) {
    case PQR_BOOLEAN: return 1;
    case PQR_INT32:
    case PQR_FLOAT: return 4;
    case PQR_INT64:
    case PQR_DOUBLE: return 8;
    case PQR_INT96: return 12;
    case PQR_FIXED_LEN_BYTE_ARRAY: return info->type_length > 0 ? (size_t)info->type_length : 0;
    case PQR_BYTE_ARRAY: return 0;
    }
    return 0;
}

size_t pqr_value_size(pqr_type type)
{
    switch (type) {
    case PQR_BOOLEAN: return 1;
    case PQR_INT32:
    case PQR_FLOAT: return 4;
    case PQR_INT64:
    case PQR_DOUBLE: return 8;
    case PQR_INT96: return sizeof(pqr_int96);
    case PQR_BYTE_ARRAY:
    case PQR_FIXED_LEN_BYTE_ARRAY: return sizeof(pqr_bytes);
    }
    return 0;
}

static uint64_t read_varint(const uint8_t **cursor, const uint8_t *end, bool *ok)
{
    uint64_t value = 0;
    for (unsigned shift = 0; shift < 64; shift += 7) {
        if (*cursor >= end) {
            *ok = false;
            return 0;
        }
        uint8_t byte = *(*cursor)++;
        value |= (uint64_t)(byte & 0x7Fu) << shift;
        if ((byte & 0x80u) == 0) {
            return value;
        }
    }
    *ok = false;
    return 0;
}

static pqr_status levels_init(level_decoder *levels, int32_t encoding, unsigned width, uint32_t count,
                              const uint8_t **cursor, const uint8_t *end, bool length_prefixed)
{
    memset(levels, 0, sizeof(*levels));
    if (encoding == PQR_ENCODING_BIT_PACKED) {
        size_t bytes = ((size_t)count * width + 7u) / 8u;
        if ((size_t)(end - *cursor) < bytes) return PQR_ERR_FORMAT;
        levels->packed = true;
        levels->data = *cursor;
        levels->bit_end = (size_t)count * width;
        levels->width = width;
        *cursor += bytes;
        return PQR_OK;
    }
    if (encoding != PQR_ENCODING_RLE) {
        return PQR_ERR_UNSUPPORTED;
    }
    const uint8_t *start = *cursor;
    const uint8_t *stop = end;
    if (length_prefixed) {
        if (end - *cursor < 4) return PQR_ERR_FORMAT;
        uint32_t length = pqr_load32(*cursor);
        start += 4;
        if ((size_t)(end - start) < length) return PQR_ERR_FORMAT;
        stop = start + length;
    }
    pqr_rle_init(&levels->rle, start, stop, width);
    *cursor = stop;
    return PQR_OK;
}

static size_t levels_read(level_decoder *levels, uint16_t *out, size_t count, uint16_t max_level, size_t *present)
{
    if (!levels->packed) {
        return pqr_rle_read_levels(&levels->rle, out, count, max_level, present);
    }
    size_t done = 0;
    size_t defined = 0;
    for (; done < count && levels->bit + levels->width <= levels->bit_end; done++) {
        uint16_t value = 0;
        for (unsigned i = 0; i < levels->width; i++, levels->bit++) {
            value = (uint16_t)(value << 1 | ((levels->data[levels->bit >> 3] >> (7 - (levels->bit & 7u))) & 1u));
        }
        if (value > max_level) {
            return 0;
        }
        out[done] = value;
        defined += value == max_level;
    }
    *present += defined;
    return done;
}

static pqr_status delta_init(delta_decoder *delta, const uint8_t *pos, const uint8_t *end)
{
    memset(delta, 0, sizeof(*delta));
    bool ok = true;
    uint64_t block_size = read_varint(&pos, end, &ok);
    uint64_t miniblocks = read_varint(&pos, end, &ok);
    uint64_t total = read_varint(&pos, end, &ok);
    uint64_t first = read_varint(&pos, end, &ok);
    if (!ok || block_size == 0 || block_size % 128 != 0 || miniblocks == 0 || miniblocks > PQR_MAX_MINIBLOCKS
        || block_size % miniblocks != 0 || (block_size / miniblocks) % 32 != 0) {
        return PQR_ERR_FORMAT;
    }
    delta->pos = pos;
    delta->end = end;
    delta->miniblocks = (uint32_t)miniblocks;
    delta->per_miniblock = (uint32_t)(block_size / miniblocks);
    delta->remaining = total;
    delta->first = (first >> 1) ^ ((uint64_t)0 - (first & 1u));
    delta->miniblock = delta->miniblocks;
    return PQR_OK;
}

static pqr_status delta_next_miniblock(delta_decoder *delta)
{
    if (delta->miniblock == delta->miniblocks) {
        bool ok = true;
        uint64_t raw = read_varint(&delta->pos, delta->end, &ok);
        if (!ok || (size_t)(delta->end - delta->pos) < delta->miniblocks) {
            return PQR_ERR_FORMAT;
        }
        delta->min_delta = (raw >> 1) ^ ((uint64_t)0 - (raw & 1u));
        memcpy(delta->widths, delta->pos, delta->miniblocks);
        delta->pos += delta->miniblocks;
        delta->miniblock = 0;
    }
    unsigned width = delta->widths[delta->miniblock++];
    if (width > 64) {
        return PQR_ERR_FORMAT;
    }
    uint64_t needed_values = delta->remaining < delta->per_miniblock ? delta->remaining : delta->per_miniblock;
    size_t needed = (size_t)((needed_values * width + 7u) / 8u);
    size_t bytes = (size_t)delta->per_miniblock * width / 8u;
    size_t available = (size_t)(delta->end - delta->pos);
    if (available < needed) {
        return PQR_ERR_FORMAT;
    }
    delta->data = delta->pos;
    delta->pos += bytes < available ? bytes : available;
    delta->width = width;
    delta->bit = 0;
    delta->left = delta->per_miniblock;
    delta->unpacked_index = 0;
    delta->unpacked_count = 0;
    return PQR_OK;
}

static inline uint64_t delta_extract(delta_decoder *delta)
{
    unsigned width = delta->width;
    uint32_t bit = delta->bit;
    delta->bit = bit + width;
    if (width == 0) {
        return 0;
    }
    if (width <= 25) {
        return (pqr_load32(delta->data + (bit >> 3)) >> (bit & 7u)) & ((1u << width) - 1u);
    }
    if (width <= 32) {
        uint64_t window = pqr_load64(delta->data + (bit >> 3)) >> (bit & 7u);
        return window & ((UINT64_C(1) << width) - 1u);
    }
    uint64_t low = (pqr_load64(delta->data + (bit >> 3)) >> (bit & 7u)) & UINT32_MAX;
    uint32_t high_bit = bit + 32;
    uint64_t high = pqr_load64(delta->data + (high_bit >> 3)) >> (high_bit & 7u);
    if (width < 64) {
        high &= (UINT64_C(1) << (width - 32)) - 1u;
    }
    return low | high << 32;
}

static inline bool delta_has_buffered(const delta_decoder *delta)
{
    return delta->unpacked_index < delta->unpacked_count;
}

static inline bool delta_chunk_fits(const delta_decoder *delta)
{
    size_t chunk_end = (size_t)(delta->bit >> 3) + DELTA_CHUNK * delta->width / 8u;
    return chunk_end <= (size_t)(delta->end - delta->data);
}

static pqr_status delta_read(delta_decoder *delta, void *out, size_t count, bool narrow)
{
    int32_t *out32 = out;
    int64_t *out64 = out;
    size_t i = 0;
    if (count > 0 && !delta->started) {
        if (delta->remaining == 0) return PQR_ERR_FORMAT;
        delta->started = true;
        delta->last = delta->first;
        delta->remaining--;
        if (narrow) out32[0] = (int32_t)(uint32_t)delta->last; else out64[0] = (int64_t)delta->last;
        i = 1;
    }
    while (i < count) {
        if (delta->remaining == 0) {
            return PQR_ERR_FORMAT;
        }
        if (delta->left == 0) {
            pqr_status status = delta_next_miniblock(delta);
            if (status != PQR_OK) return status;
        }
        size_t take_count = count - i;
        if (take_count > delta->left) take_count = delta->left;
        if (take_count > delta->remaining) take_count = (size_t)delta->remaining;
        uint64_t last = delta->last;
        uint64_t min_delta = delta->min_delta;
        if (delta->width == 0) {
            if (narrow) {
                uint32_t current = (uint32_t)last;
                uint32_t step = (uint32_t)min_delta;
                for (size_t k = 0; k < take_count; k++) {
                    current += step;
                    out32[i + k] = (int32_t)current;
                }
                last = current;
            } else {
                for (size_t k = 0; k < take_count; k++) {
                    last += min_delta;
                    out64[i + k] = (int64_t)last;
                }
            }
        } else if (delta->width <= 32 && (delta_has_buffered(delta) || delta_chunk_fits(delta))) {
            if (!delta_has_buffered(delta)) {
                pqr_unpack(delta->data + (delta->bit >> 3), delta->width, delta->unpacked,
                           DELTA_CHUNK / PQR_RLE_GROUP);
                delta->bit += DELTA_CHUNK * delta->width;
                delta->unpacked_index = 0;
                delta->unpacked_count = DELTA_CHUNK;
            }
            if (take_count > delta->unpacked_count - delta->unpacked_index) {
                take_count = delta->unpacked_count - delta->unpacked_index;
            }
            const uint32_t *source = delta->unpacked + delta->unpacked_index;
            if (narrow) {
                uint32_t current = (uint32_t)last;
                uint32_t step = (uint32_t)min_delta;
                for (size_t k = 0; k < take_count; k++) {
                    current += step + source[k];
                    out32[i + k] = (int32_t)current;
                }
                last = current;
            } else {
                for (size_t k = 0; k < take_count; k++) {
                    last += min_delta + source[k];
                    out64[i + k] = (int64_t)last;
                }
            }
            delta->unpacked_index += (uint32_t)take_count;
        } else if (narrow) {
            for (size_t k = 0; k < take_count; k++) {
                last += min_delta + delta_extract(delta);
                out32[i + k] = (int32_t)(uint32_t)last;
            }
        } else {
            for (size_t k = 0; k < take_count; k++) {
                last += min_delta + delta_extract(delta);
                out64[i + k] = (int64_t)last;
            }
        }
        delta->last = last;
        delta->left -= (uint32_t)take_count;
        delta->remaining -= take_count;
        i += take_count;
    }
    return PQR_OK;
}

static pqr_status read_lengths(pqr_column *column, size_t *top, const uint8_t **cursor, const uint8_t *end,
                               int32_t **lengths, uint32_t *count)
{
    delta_decoder delta;
    pqr_status status = delta_init(&delta, *cursor, end);
    if (status != PQR_OK) return status;
    if (delta.remaining > UINT32_MAX / sizeof(int32_t)) return PQR_ERR_FORMAT;
    *count = (uint32_t)delta.remaining;
    *lengths = (int32_t *)(void *)take(column, top, (size_t)*count * sizeof(int32_t) + 4);
    if (!*lengths) return PQR_ERR_MEMORY;
    status = delta_read(&delta, *lengths, *count, true);
    if (status != PQR_OK) return status;
    for (uint32_t i = 0; i < *count; i++) {
        if ((*lengths)[i] < 0) return PQR_ERR_FORMAT;
    }
    *cursor = delta.pos;
    return PQR_OK;
}

static pqr_status materialize_delta_length(pqr_column *column, size_t *top, const uint8_t *cursor,
                                           const uint8_t *end)
{
    int32_t *lengths;
    uint32_t count;
    pqr_status status = read_lengths(column, top, &cursor, end, &lengths, &count);
    if (status != PQR_OK) return status;
    pqr_bytes *items = (pqr_bytes *)(void *)take(column, top, (size_t)count * sizeof(pqr_bytes) + 8);
    if (!items) return PQR_ERR_MEMORY;
    for (uint32_t i = 0; i < count; i++) {
        if ((size_t)(end - cursor) < (size_t)lengths[i]) return PQR_ERR_FORMAT;
        items[i] = (pqr_bytes){ cursor, (uint32_t)lengths[i] };
        cursor += lengths[i];
    }
    column->items = items;
    column->item_count = count;
    return PQR_OK;
}

static pqr_status materialize_delta_bytes(pqr_column *column, size_t *top, const uint8_t *cursor,
                                          const uint8_t *end)
{
    int32_t *prefixes;
    int32_t *suffixes;
    uint32_t count;
    uint32_t suffix_count;
    pqr_status status = read_lengths(column, top, &cursor, end, &prefixes, &count);
    if (status == PQR_OK) status = read_lengths(column, top, &cursor, end, &suffixes, &suffix_count);
    if (status != PQR_OK) return status;
    if (suffix_count != count) return PQR_ERR_FORMAT;
    uint64_t total = 0;
    uint64_t previous = 0;
    uint64_t suffix_bytes = 0;
    for (uint32_t i = 0; i < count; i++) {
        if ((uint64_t)prefixes[i] > previous) return PQR_ERR_FORMAT;
        previous = (uint64_t)prefixes[i] + (uint64_t)suffixes[i];
        total += previous;
        suffix_bytes += (uint64_t)suffixes[i];
    }
    if (suffix_bytes > (uint64_t)(end - cursor) || total > SIZE_MAX / 2) return PQR_ERR_FORMAT;
    pqr_bytes *items = (pqr_bytes *)(void *)take(column, top, (size_t)count * sizeof(pqr_bytes) + 8);
    uint8_t *out = take(column, top, (size_t)total + 8);
    if (!items || !out) return PQR_ERR_MEMORY;
    pqr_bytes last = { out, 0 };
    for (uint32_t i = 0; i < count; i++) {
        size_t prefix = (size_t)prefixes[i];
        size_t suffix = (size_t)suffixes[i];
        copy_chunks(out, last.data, prefix);
        copy_chunks(out + prefix, cursor, suffix);
        cursor += suffix;
        items[i] = (pqr_bytes){ out, (uint32_t)(prefix + suffix) };
        last = items[i];
        out += prefix + suffix;
    }
    if (column->info->type == PQR_FIXED_LEN_BYTE_ARRAY) {
        for (uint32_t i = 0; i < count; i++) {
            if (items[i].length != column->width) return PQR_ERR_FORMAT;
        }
    }
    column->items = items;
    column->item_count = count;
    return PQR_OK;
}

static pqr_status parse_page_header(pqr_tin *tin, page_header *header)
{
    memset(header, 0, sizeof(*header));
    header->is_compressed = true;
    int16_t last = 0;
    uint8_t type;
    int16_t id;
    while (pqr_tin_field(tin, &last, &type, &id)) {
        if ((id == 5 || id == 7 || id == 8) && type == PQR_TC_STRUCT) {
            int16_t inner_last = 0;
            uint8_t inner_type;
            int16_t inner;
            header->has_data |= id == 5;
            header->has_dictionary |= id == 7;
            header->has_data_v2 |= id == 8;
            while (pqr_tin_field(tin, &inner_last, &inner_type, &inner)) {
                if (inner_type == PQR_TC_I32) {
                    int32_t value = pqr_tin_i32(tin);
                    if (inner == 1) header->num_values = value;
                    else if (id == 5 && inner == 2) header->encoding = value;
                    else if (id == 5 && inner == 3) header->definition_encoding = value;
                    else if (id == 5 && inner == 4) header->repetition_encoding = value;
                    else if (id == 7 && inner == 2) header->encoding = value;
                    else if (id == 8 && inner == 4) header->encoding = value;
                    else if (id == 8 && inner == 5) header->definition_length = value;
                    else if (id == 8 && inner == 6) header->repetition_length = value;
                    continue;
                }
                if (id == 8 && inner == 7 && (inner_type == PQR_TC_TRUE || inner_type == PQR_TC_FALSE)) {
                    header->is_compressed = inner_type == PQR_TC_TRUE;
                    continue;
                }
                pqr_tin_skip(tin, inner_type, 0);
            }
            continue;
        }
        if (type == PQR_TC_I32 && id >= 1 && id <= 3) {
            int32_t value = pqr_tin_i32(tin);
            if (id == 1) header->type = value;
            else if (id == 2) header->uncompressed = value;
            else header->compressed = value;
            continue;
        }
        pqr_tin_skip(tin, type, 0);
    }
    if (tin->status != PQR_OK) return tin->status;
    if (header->uncompressed < 0 || header->compressed < 0 || header->num_values < 0
        || header->definition_length < 0 || header->repetition_length < 0) {
        return PQR_ERR_FORMAT;
    }
    return PQR_OK;
}

static pqr_status read_header(const pqr_source *source, uint64_t position, uint64_t end, page_header *header,
                              size_t *header_size)
{
    uint8_t window[HEADER_WINDOW];
    pqr_tin tin;
    pqr_tin_source(&tin, source, position, end - position, window, sizeof(window));
    pqr_status status = parse_page_header(&tin, header);
    if (status != PQR_OK) return status;
    *header_size = (size_t)(pqr_tin_offset(&tin) - position);
    if ((uint64_t)*header_size + (uint64_t)header->compressed > end - position) {
        return PQR_ERR_FORMAT;
    }
    return PQR_OK;
}

static pqr_status load_body(pqr_column *column, const page_header *header, uint64_t body_offset, size_t *top,
                            const uint8_t **data)
{
    const pqr_source *source = &column->reader->source;
    size_t compressed = (size_t)header->compressed;
    size_t uncompressed = (size_t)header->uncompressed;
    pqr_codec codec = column->chunk->codec;
    bool plain = codec == PQR_CODEC_UNCOMPRESSED || (header->has_data_v2 && !header->is_compressed);
    uint64_t mapped_length = (uint64_t)compressed + PQR_PADDING;
    bool mappable = source->map && mapped_length <= source->size && body_offset <= source->size - mapped_length;
    const uint8_t *mapped = mappable ? source->map(source->context, body_offset, (size_t)mapped_length) : NULL;
    if (plain && mapped) {
        *data = mapped;
        return PQR_OK;
    }
    uint8_t *output = take(column, top, (plain ? compressed : uncompressed) + PQR_PADDING);
    if (!output) return PQR_ERR_MEMORY;
    if (plain) {
        pqr_status status = source->read(source->context, body_offset, output, compressed);
        memset(output + compressed, 0, PQR_PADDING);
        *data = output;
        return status;
    }
    size_t prefix = header->has_data_v2 ? (size_t)header->definition_length + (size_t)header->repetition_length : 0;
    if (prefix > compressed || prefix > uncompressed) return PQR_ERR_FORMAT;
    size_t scratch_top = *top;
    size_t workspace_size = pqr_codec_workspace(codec);
    void *workspace = workspace_size ? take(column, &scratch_top, workspace_size) : NULL;
    const uint8_t *input = mapped;
    if (!input) {
        uint8_t *copy = take(column, &scratch_top, compressed + PQR_PADDING);
        if (!copy) return PQR_ERR_MEMORY;
        pqr_status status = source->read(source->context, body_offset, copy, compressed);
        if (status != PQR_OK) return status;
        memset(copy + compressed, 0, PQR_PADDING);
        input = copy;
    }
    if (workspace_size && !workspace) return PQR_ERR_MEMORY;
    pqr_status status = PQR_OK;
    memcpy(output, input, prefix);
    if (compressed > prefix || uncompressed > prefix) {
        status = pqr_decompress(codec, input + prefix, compressed - prefix, output + prefix, uncompressed - prefix,
                                workspace);
    }
    memset(output + uncompressed, 0, PQR_PADDING);
    *data = output;
    return status;
}

static size_t page_data_length(const pqr_column *column, const page_header *header)
{
    bool plain = column->chunk->codec == PQR_CODEC_UNCOMPRESSED || (header->has_data_v2 && !header->is_compressed);
    return (size_t)(plain ? header->compressed : header->uncompressed);
}

static pqr_status setup_dictionary(pqr_column *column, const page_header *header, const uint8_t *data,
                                   size_t length, size_t *top)
{
    uint32_t count = (uint32_t)header->num_values;
    const pqr_column_info *info = column->info;
    if (info->type == PQR_BOOLEAN) {
        return PQR_ERR_FORMAT;
    }
    if (info->type == PQR_BYTE_ARRAY) {
        pqr_bytes *items = (pqr_bytes *)(void *)take(column, top, (size_t)count * sizeof(pqr_bytes) + 8);
        if (!items) return PQR_ERR_MEMORY;
        const uint8_t *cursor = data;
        const uint8_t *end = data + length;
        for (uint32_t i = 0; i < count; i++) {
            if (end - cursor < 4) return PQR_ERR_FORMAT;
            uint32_t size = pqr_load32(cursor);
            cursor += 4;
            if ((size_t)(end - cursor) < size) return PQR_ERR_FORMAT;
            items[i] = (pqr_bytes){ cursor, size };
            cursor += size;
        }
        column->dictionary_items = items;
    } else {
        if ((uint64_t)count * column->width > length) return PQR_ERR_FORMAT;
        column->dictionary_values = data;
    }
    column->dictionary_count = count;
    column->has_dictionary = true;
    return PQR_OK;
}

static pqr_status setup_values(pqr_column *column, int32_t encoding, const uint8_t *start, const uint8_t *end,
                               size_t *top)
{
    pqr_type type = column->info->type;
    column->values = start;
    column->values_end = end;
    column->bit = 0;
    column->items = NULL;
    column->item_count = 0;
    column->item_index = 0;
    switch (encoding) {
    case PQR_ENCODING_PLAIN:
        if (type == PQR_BOOLEAN) column->kind = VALUES_PLAIN_BOOLEAN;
        else if (type == PQR_BYTE_ARRAY) column->kind = VALUES_PLAIN_BYTE_ARRAY;
        else if (type == PQR_FIXED_LEN_BYTE_ARRAY) column->kind = VALUES_PLAIN_FIXED_BYTES;
        else column->kind = VALUES_PLAIN;
        return PQR_OK;
    case PQR_ENCODING_PLAIN_DICTIONARY:
    case PQR_ENCODING_RLE_DICTIONARY: {
        column->kind = VALUES_DICTIONARY;
        if (start >= end) {
            pqr_rle_init(&column->indices, start, start, 0);
            return PQR_OK;
        }
        unsigned width = start[0];
        if (!column->has_dictionary || width > 32) return PQR_ERR_FORMAT;
        pqr_rle_init(&column->indices, start + 1, end, width);
        return PQR_OK;
    }
    case PQR_ENCODING_RLE: {
        if (type != PQR_BOOLEAN) return PQR_ERR_UNSUPPORTED;
        column->kind = VALUES_RLE_BOOLEAN;
        pqr_rle_init(&column->indices, start, start, 1);
        if (end - start < 4) return start == end ? PQR_OK : PQR_ERR_FORMAT;
        uint32_t length = pqr_load32(start);
        if ((size_t)(end - start - 4) < length) return PQR_ERR_FORMAT;
        pqr_rle_init(&column->indices, start + 4, start + 4 + length, 1);
        column->kind = VALUES_RLE_BOOLEAN;
        return PQR_OK;
    }
    case PQR_ENCODING_DELTA_BINARY_PACKED:
        if (type != PQR_INT32 && type != PQR_INT64) return PQR_ERR_UNSUPPORTED;
        column->kind = VALUES_DELTA;
        memset(&column->delta, 0, sizeof(column->delta));
        return start == end ? PQR_OK : delta_init(&column->delta, start, end);
    case PQR_ENCODING_DELTA_LENGTH_BYTE_ARRAY:
        if (type != PQR_BYTE_ARRAY) return PQR_ERR_UNSUPPORTED;
        column->kind = VALUES_ITEMS;
        return start == end ? PQR_OK : materialize_delta_length(column, top, start, end);
    case PQR_ENCODING_DELTA_BYTE_ARRAY:
        if (type != PQR_BYTE_ARRAY && type != PQR_FIXED_LEN_BYTE_ARRAY) return PQR_ERR_UNSUPPORTED;
        column->kind = VALUES_ITEMS;
        return start == end ? PQR_OK : materialize_delta_bytes(column, top, start, end);
    case PQR_ENCODING_BYTE_STREAM_SPLIT: {
        size_t width = column->width;
        if (width == 0 || type == PQR_BOOLEAN || type == PQR_BYTE_ARRAY || type == PQR_INT96) {
            return PQR_ERR_UNSUPPORTED;
        }
        size_t length = (size_t)(end - start);
        if (length % width != 0) return PQR_ERR_FORMAT;
        column->split_base = start;
        column->split_count = (uint32_t)(length / width);
        column->split_index = 0;
        column->kind = VALUES_SPLIT;
        if (type != PQR_FIXED_LEN_BYTE_ARRAY) {
            return PQR_OK;
        }
        uint32_t count = column->split_count;
        pqr_bytes *items = (pqr_bytes *)(void *)take(column, top, (size_t)count * sizeof(pqr_bytes) + 8);
        uint8_t *bytes = take(column, top, (size_t)count * width + 8);
        if (!items || !bytes) return PQR_ERR_MEMORY;
        for (uint32_t i = 0; i < count; i++) {
            for (size_t s = 0; s < width; s++) bytes[i * width + s] = start[s * count + i];
            items[i] = (pqr_bytes){ bytes + i * width, (uint32_t)width };
        }
        column->items = items;
        column->item_count = count;
        column->kind = VALUES_ITEMS;
        return PQR_OK;
    }
    default:
        return PQR_ERR_UNSUPPORTED;
    }
}

static pqr_status setup_data_page(pqr_column *column, const page_header *header, const uint8_t *data, size_t length,
                                  size_t *top)
{
    const pqr_column_info *info = column->info;
    const uint8_t *cursor = data;
    const uint8_t *end = data + length;
    uint32_t count = (uint32_t)header->num_values;
    unsigned rep_width = pqr_bit_width(info->max_repetition_level);
    unsigned def_width = pqr_bit_width(info->max_definition_level);
    pqr_status status = PQR_OK;
    if (header->has_data_v2) {
        size_t rep_length = (size_t)header->repetition_length;
        size_t def_length = (size_t)header->definition_length;
        if (rep_length + def_length > length) return PQR_ERR_FORMAT;
        pqr_rle_init(&column->repetition.rle, cursor, cursor + rep_length, rep_width);
        column->repetition.packed = false;
        cursor += rep_length;
        pqr_rle_init(&column->definition.rle, cursor, cursor + def_length, def_width);
        column->definition.packed = false;
        cursor += def_length;
    } else {
        if (info->max_repetition_level > 0) {
            status = levels_init(&column->repetition, header->repetition_encoding, rep_width, count, &cursor, end,
                                 true);
        }
        if (status == PQR_OK && info->max_definition_level > 0) {
            status = levels_init(&column->definition, header->definition_encoding, def_width, count, &cursor, end,
                                 true);
        }
        if (status != PQR_OK) return status;
    }
    status = setup_values(column, header->encoding, cursor, end, top);
    if (status != PQR_OK) return status;
    column->levels_left = count;
    return PQR_OK;
}

static pqr_status next_data_page(pqr_column *column, bool *finished)
{
    const pqr_source *source = &column->reader->source;
    while (column->position < column->end) {
        page_header header;
        size_t header_size;
        pqr_status status = read_header(source, column->position, column->end, &header, &header_size);
        if (status != PQR_OK) return status;
        uint64_t body = column->position + header_size;
        column->position = body + (uint64_t)header.compressed;
        if (header.type == PAGE_DICTIONARY && header.has_dictionary) {
            if (column->has_dictionary) return PQR_ERR_FORMAT;
            if (header.encoding != PQR_ENCODING_PLAIN && header.encoding != PQR_ENCODING_PLAIN_DICTIONARY) {
                return PQR_ERR_UNSUPPORTED;
            }
            size_t top = column->dictionary_end;
            const uint8_t *data;
            status = load_body(column, &header, body, &top, &data);
            if (status != PQR_OK) return status;
            status = setup_dictionary(column, &header, data, page_data_length(column, &header), &top);
            if (status != PQR_OK) return status;
            column->dictionary_end = top;
            continue;
        }
        if ((header.type == PAGE_DATA && header.has_data) || (header.type == PAGE_DATA_V2 && header.has_data_v2)) {
            if (header.num_values == 0) {
                continue;
            }
            size_t top = column->dictionary_end;
            const uint8_t *data;
            status = load_body(column, &header, body, &top, &data);
            if (status != PQR_OK) return status;
            return setup_data_page(column, &header, data, page_data_length(column, &header), &top);
        }
    }
    *finished = true;
    return PQR_OK;
}

static void gather_dictionary(const pqr_column *column, uint8_t *out, const uint32_t *indices, size_t count)
{
    size_t width = column->width;
    const uint8_t *values = column->dictionary_values;
    switch (column->info->type) {
    case PQR_BYTE_ARRAY: {
        pqr_bytes *target = (pqr_bytes *)(void *)out;
        for (size_t i = 0; i < count; i++) target[i] = column->dictionary_items[indices[i]];
        return;
    }
    case PQR_FIXED_LEN_BYTE_ARRAY: {
        pqr_bytes *target = (pqr_bytes *)(void *)out;
        for (size_t i = 0; i < count; i++) target[i] = (pqr_bytes){ values + (size_t)indices[i] * width, (uint32_t)width };
        return;
    }
    default:
        break;
    }
    if (width == 4) {
        for (size_t i = 0; i < count; i++) pqr_store32(out + i * 4, pqr_load32(values + (size_t)indices[i] * 4));
    } else if (width == 8) {
        for (size_t i = 0; i < count; i++) {
            const uint8_t *source = values + (size_t)indices[i] * 8;
            pqr_store32(out + i * 8, pqr_load32(source));
            pqr_store32(out + i * 8 + 4, pqr_load32(source + 4));
        }
    } else {
        for (size_t i = 0; i < count; i++) memcpy(out + i * width, values + (size_t)indices[i] * width, width);
    }
}

static void fill_dictionary(const pqr_column *column, uint8_t *out, uint32_t index, size_t count)
{
    size_t size = pqr_value_size(column->info->type);
    uint8_t value[sizeof(pqr_int96)];
    gather_dictionary(column, value, &index, 1);
    if (size == 4) {
        uint32_t word = pqr_load32(value);
        for (size_t i = 0; i < count; i++) pqr_store32(out + i * 4, word);
        return;
    }
    if (size == 8) {
        uint32_t low = pqr_load32(value);
        uint32_t high = pqr_load32(value + 4);
        for (size_t i = 0; i < count; i++) {
            pqr_store32(out + i * 8, low);
            pqr_store32(out + i * 8 + 4, high);
        }
        return;
    }
    for (size_t i = 0; i < count; i++) memcpy(out + i * size, value, size);
}

static pqr_status decode_dictionary(pqr_column *column, uint8_t *out, size_t count)
{
    uint32_t indices[INDEX_BATCH];
    size_t size = pqr_value_size(column->info->type);
    uint32_t limit = column->dictionary_count;
    size_t done = 0;
    while (done < count) {
        size_t want = count - done < INDEX_BATCH ? count - done : INDEX_BATCH;
        pqr_rle_span span = pqr_rle_take(&column->indices, indices, want);
        if (span.count == 0) return PQR_ERR_FORMAT;
        if (span.run) {
            if (span.value >= limit) return PQR_ERR_FORMAT;
            fill_dictionary(column, out + done * size, span.value, span.count);
        } else {
            uint32_t largest = 0;
            for (size_t i = 0; i < span.count; i++) largest = indices[i] > largest ? indices[i] : largest;
            if (largest >= limit) return PQR_ERR_FORMAT;
            gather_dictionary(column, out + done * size, indices, span.count);
        }
        done += span.count;
    }
    return PQR_OK;
}

static pqr_status decode_values(pqr_column *column, uint8_t *out, size_t count)
{
    if (count == 0) {
        return PQR_OK;
    }
    size_t width = column->width;
    switch (column->kind) {
    case VALUES_PLAIN: {
        size_t bytes = count * width;
        if ((size_t)(column->values_end - column->values) < bytes) return PQR_ERR_FORMAT;
        memcpy(out, column->values, bytes);
        column->values += bytes;
        return PQR_OK;
    }
    case VALUES_PLAIN_BOOLEAN: {
        size_t limit = (size_t)(column->values_end - column->values) * 8;
        if (limit - column->bit < count || column->bit > limit) return PQR_ERR_FORMAT;
        for (size_t i = 0; i < count; i++, column->bit++) {
            out[i] = (uint8_t)((column->values[column->bit >> 3] >> (column->bit & 7u)) & 1u);
        }
        return PQR_OK;
    }
    case VALUES_PLAIN_BYTE_ARRAY: {
        pqr_bytes *target = (pqr_bytes *)(void *)out;
        const uint8_t *cursor = column->values;
        const uint8_t *end = column->values_end;
        for (size_t i = 0; i < count; i++) {
            if (end - cursor < 4) return PQR_ERR_FORMAT;
            uint32_t length = pqr_load32(cursor);
            cursor += 4;
            if ((size_t)(end - cursor) < length) return PQR_ERR_FORMAT;
            target[i] = (pqr_bytes){ cursor, length };
            cursor += length;
        }
        column->values = cursor;
        return PQR_OK;
    }
    case VALUES_PLAIN_FIXED_BYTES: {
        pqr_bytes *target = (pqr_bytes *)(void *)out;
        if ((size_t)(column->values_end - column->values) < count * width) return PQR_ERR_FORMAT;
        for (size_t i = 0; i < count; i++) target[i] = (pqr_bytes){ column->values + i * width, (uint32_t)width };
        column->values += count * width;
        return PQR_OK;
    }
    case VALUES_DICTIONARY:
        if (!column->has_dictionary) return PQR_ERR_FORMAT;
        return decode_dictionary(column, out, count);
    case VALUES_RLE_BOOLEAN: {
        uint32_t chunk[INDEX_BATCH];
        for (size_t done = 0; done < count;) {
            size_t take_count = count - done < INDEX_BATCH ? count - done : INDEX_BATCH;
            if (pqr_rle_read32(&column->indices, chunk, take_count) != take_count) return PQR_ERR_FORMAT;
            for (size_t i = 0; i < take_count; i++) out[done + i] = (uint8_t)chunk[i];
            done += take_count;
        }
        return PQR_OK;
    }
    case VALUES_DELTA:
        return delta_read(&column->delta, out, count, column->info->type == PQR_INT32);
    case VALUES_SPLIT: {
        if (column->split_count - column->split_index < count) return PQR_ERR_FORMAT;
        const uint8_t *base = column->split_base + column->split_index;
        size_t stride = column->split_count;
        if (width == 4 || width == 8) {
            const uint8_t *s0 = base;
            const uint8_t *s1 = s0 + stride;
            const uint8_t *s2 = s1 + stride;
            const uint8_t *s3 = s2 + stride;
            for (size_t i = 0; i < count; i++) {
                uint32_t low = (uint32_t)s0[i] | (uint32_t)s1[i] << 8 | (uint32_t)s2[i] << 16 | (uint32_t)s3[i] << 24;
                pqr_store32(out + i * width, low);
            }
            if (width == 8) {
                const uint8_t *s4 = s3 + stride;
                const uint8_t *s5 = s4 + stride;
                const uint8_t *s6 = s5 + stride;
                const uint8_t *s7 = s6 + stride;
                for (size_t i = 0; i < count; i++) {
                    uint32_t high = (uint32_t)s4[i] | (uint32_t)s5[i] << 8 | (uint32_t)s6[i] << 16
                        | (uint32_t)s7[i] << 24;
                    pqr_store32(out + i * 8 + 4, high);
                }
            }
        } else {
            for (size_t i = 0; i < count; i++) {
                for (size_t s = 0; s < width; s++) out[i * width + s] = base[s * stride + i];
            }
        }
        column->split_index += (uint32_t)count;
        return PQR_OK;
    }
    case VALUES_ITEMS: {
        if (column->item_count - column->item_index < count) return PQR_ERR_FORMAT;
        memcpy(out, column->items + column->item_index, count * sizeof(pqr_bytes));
        column->item_index += (uint32_t)count;
        return PQR_OK;
    }
    }
    return PQR_ERR_FORMAT;
}

static size_t column_header_size(void)
{
    return align8(sizeof(pqr_column));
}

pqr_status pqr_column_open(const pqr_reader *reader, size_t row_group, size_t column_index, void *memory,
                           size_t memory_size, pqr_column **out)
{
    const pqr_chunk_info *chunk = reader ? pqr_chunk_at(reader, row_group, column_index) : NULL;
    if (!chunk || !memory || !out || ((uintptr_t)memory & 7u) != 0) {
        return PQR_ERR_ARGUMENT;
    }
    if (memory_size < column_header_size()) {
        return PQR_ERR_MEMORY;
    }
    if (chunk->codec > PQR_CODEC_LZ4_RAW) {
        return PQR_ERR_UNSUPPORTED;
    }
    pqr_column *column = memory;
    memset(column, 0, sizeof(*column));
    column->reader = reader;
    column->info = pqr_column_at(reader, column_index);
    column->chunk = chunk;
    column->position = (uint64_t)pqr_chunk_start(chunk);
    column->end = column->position + (uint64_t)chunk->total_compressed_size;
    column->memory = memory;
    column->capacity = memory_size;
    column->dictionary_end = column_header_size();
    column->width = physical_width(column->info);
    if (column->info->type == PQR_FIXED_LEN_BYTE_ARRAY && column->width == 0) {
        return PQR_ERR_FORMAT;
    }
    *out = column;
    return PQR_OK;
}

pqr_status pqr_column_read(pqr_column *column, size_t max_levels, uint16_t *definition_levels,
                           uint16_t *repetition_levels, void *values, pqr_batch *batch)
{
    if (!column || !batch) {
        return PQR_ERR_ARGUMENT;
    }
    const pqr_column_info *info = column->info;
    *batch = (pqr_batch){ 0, 0 };
    if ((info->max_definition_level > 0 && !definition_levels) || (info->max_repetition_level > 0 && !repetition_levels)
        || (max_levels > 0 && !values)) {
        return PQR_ERR_ARGUMENT;
    }
    size_t value_size = pqr_value_size(info->type);
    uint16_t max_definition = info->max_definition_level;
    bool borrowed = info->type == PQR_BYTE_ARRAY || info->type == PQR_FIXED_LEN_BYTE_ARRAY;
    while (batch->levels < max_levels) {
        if (column->levels_left == 0) {
            if (borrowed && batch->values > 0) {
                break;
            }
            bool finished = false;
            pqr_status status = next_data_page(column, &finished);
            if (status != PQR_OK) return status;
            if (finished) break;
        }
        size_t count = max_levels - batch->levels;
        if (count > column->levels_left) count = column->levels_left;
        size_t present = count;
        if (info->max_repetition_level > 0) {
            size_t ignored = 0;
            if (levels_read(&column->repetition, repetition_levels + batch->levels, count, info->max_repetition_level,
                            &ignored) != count) {
                return PQR_ERR_FORMAT;
            }
        }
        if (max_definition > 0) {
            present = 0;
            if (levels_read(&column->definition, definition_levels + batch->levels, count, max_definition, &present)
                != count) {
                return PQR_ERR_FORMAT;
            }
        }
        pqr_status status = decode_values(column, (uint8_t *)values + batch->values * value_size, present);
        if (status != PQR_OK) return status;
        batch->levels += count;
        batch->values += present;
        column->levels_left -= (uint32_t)count;
    }
    return PQR_OK;
}

static size_t page_item_memory(const pqr_column_info *info, const page_header *header)
{
    size_t count = (size_t)header->num_values;
    size_t items = align8(count * sizeof(pqr_bytes) + 8);
    size_t lengths = align8(count * sizeof(int32_t) + 4);
    bool bytes = info->type == PQR_BYTE_ARRAY || info->type == PQR_FIXED_LEN_BYTE_ARRAY;
    if (!bytes) {
        return 0;
    }
    switch (header->encoding) {
    case PQR_ENCODING_DELTA_LENGTH_BYTE_ARRAY:
        return lengths + items;
    case PQR_ENCODING_DELTA_BYTE_ARRAY:
        return lengths * 2 + items + align8((size_t)header->uncompressed * 4 + 8);
    case PQR_ENCODING_BYTE_STREAM_SPLIT:
        return items + align8((size_t)header->uncompressed + 8);
    default:
        return 0;
    }
}

pqr_status pqr_column_memory_required(const pqr_reader *reader, size_t row_group, size_t column_index,
                                      size_t *bytes)
{
    const pqr_chunk_info *chunk = reader ? pqr_chunk_at(reader, row_group, column_index) : NULL;
    if (!chunk || !bytes) {
        return PQR_ERR_ARGUMENT;
    }
    const pqr_column_info *info = pqr_column_at(reader, column_index);
    size_t workspace = align8(pqr_codec_workspace(chunk->codec));
    uint64_t position = (uint64_t)pqr_chunk_start(chunk);
    uint64_t end = position + (uint64_t)chunk->total_compressed_size;
    size_t dictionary = 0;
    size_t dictionary_peak = 0;
    size_t largest_page = 0;
    while (position < end) {
        page_header header;
        size_t header_size;
        pqr_status status = read_header(&reader->source, position, end, &header, &header_size);
        if (status != PQR_OK) return status;
        position += header_size + (uint64_t)header.compressed;
        bool plain = chunk->codec == PQR_CODEC_UNCOMPRESSED || (header.has_data_v2 && !header.is_compressed);
        size_t compressed = align8((size_t)header.compressed + PQR_PADDING);
        size_t output = plain ? compressed : align8((size_t)header.uncompressed + PQR_PADDING);
        size_t scratch = plain ? 0 : workspace + compressed;
        if (header.type == PAGE_DICTIONARY) {
            bool strings = info->type == PQR_BYTE_ARRAY || info->type == PQR_FIXED_LEN_BYTE_ARRAY;
            dictionary = output + (strings ? align8((size_t)header.num_values * sizeof(pqr_bytes) + 8) : 0);
            dictionary_peak = output + scratch;
            continue;
        }
        size_t items = page_item_memory(info, &header);
        size_t page = output + (scratch > items ? scratch : items);
        if (page > largest_page) largest_page = page;
    }
    size_t resident = dictionary + largest_page;
    *bytes = column_header_size() + (resident > dictionary_peak ? resident : dictionary_peak);
    return PQR_OK;
}
