#include <string.h>

#include "pqr_internal.h"

#define MAX_BITS 15u
#define LITLEN_BITS 11u
#define DIST_BITS 9u
#define CODELEN_BITS 7u
#define LITLEN_SYMBOLS 288u
#define DIST_SYMBOLS 32u
#define CODELEN_SYMBOLS 19u
#define LITERAL_FLAG 0x80000000u
#define KIND_INVALID 0x10u
#define KIND_END 0x20u
#define KIND_LENGTH 0x40u
#define KIND_DISTANCE_INVALID 0x80u

typedef enum {
    ALPHABET_LITLEN,
    ALPHABET_DIST,
    ALPHABET_CODELEN,
} alphabet;

typedef struct {
    uint16_t count[MAX_BITS + 1];
    uint16_t symbols[LITLEN_SYMBOLS];
} code_index;

typedef struct {
    uint32_t litlen_table[1u << LITLEN_BITS];
    uint32_t dist_table[1u << DIST_BITS];
    code_index litlen;
    code_index dist;
    uint8_t lengths[LITLEN_SYMBOLS + DIST_SYMBOLS];
} inflate_workspace;

typedef struct {
    const uint8_t *in;
    const uint8_t *end;
    uint32_t bitbuf;
    unsigned bitcount;
    size_t overrun;
} bit_reader;

static const uint16_t length_base[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258,
};
static const uint8_t length_extra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0,
};
static const uint16_t dist_base[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097,
    6145, 8193, 12289, 16385, 24577,
};
static const uint8_t dist_extra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13,
};
static const uint8_t codelen_order[CODELEN_SYMBOLS] = {
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15,
};

static inline void refill(bit_reader *reader)
{
    if (reader->end - reader->in >= 4) {
        reader->bitbuf |= pqr_load32(reader->in) << reader->bitcount;
        reader->in += (31u - reader->bitcount) >> 3;
        reader->bitcount |= 24u;
        return;
    }
    while (reader->bitcount < 24u) {
        uint32_t byte = 0;
        if (reader->in < reader->end) {
            byte = *reader->in++;
        } else {
            reader->overrun++;
        }
        reader->bitbuf |= byte << reader->bitcount;
        reader->bitcount += 8u;
    }
}

static inline uint32_t peek(const bit_reader *reader, unsigned count)
{
    return reader->bitbuf & ((1u << count) - 1u);
}

static inline void consume(bit_reader *reader, unsigned count)
{
    reader->bitbuf >>= count;
    reader->bitcount -= count;
}

static inline uint32_t take(bit_reader *reader, unsigned count)
{
    uint32_t value = peek(reader, count);
    consume(reader, count);
    return value;
}

static uint32_t symbol_entry(alphabet kind, unsigned symbol)
{
    switch (kind) {
    case ALPHABET_LITLEN:
        if (symbol < 256) return LITERAL_FLAG | (uint32_t)symbol << 8;
        if (symbol == 256) return KIND_END << 8;
        if (symbol < 286) {
            unsigned index = symbol - 257;
            return (uint32_t)length_base[index] << 16 | (KIND_LENGTH | length_extra[index]) << 8;
        }
        return KIND_INVALID << 8;
    case ALPHABET_DIST:
        if (symbol < 30) return (uint32_t)dist_base[symbol] << 16 | (uint32_t)dist_extra[symbol] << 8;
        return KIND_DISTANCE_INVALID << 8;
    default:
        return (uint32_t)symbol << 16;
    }
}

static unsigned reverse_bits(unsigned code, unsigned length)
{
    unsigned reversed = 0;
    for (unsigned i = 0; i < length; i++) {
        reversed = reversed << 1 | (code & 1u);
        code >>= 1;
    }
    return reversed;
}

static pqr_status build_code(uint32_t *table, unsigned table_bits, code_index *index, const uint8_t *lengths,
                             unsigned symbols, alphabet kind)
{
    memset(index->count, 0, sizeof(index->count));
    for (unsigned s = 0; s < symbols; s++) {
        index->count[lengths[s]]++;
    }
    index->count[0] = 0;
    int32_t left = 1;
    unsigned codes = 0;
    for (unsigned length = 1; length <= MAX_BITS; length++) {
        left <<= 1;
        left -= index->count[length];
        codes += index->count[length];
        if (left < 0) {
            return PQR_ERR_FORMAT;
        }
    }
    if (left > 0 && (kind == ALPHABET_CODELEN || codes != 1 || index->count[1] != 1) && codes != 0) {
        return PQR_ERR_FORMAT;
    }
    uint16_t offsets[MAX_BITS + 2];
    offsets[1] = 0;
    for (unsigned length = 1; length <= MAX_BITS; length++) {
        offsets[length + 1] = (uint16_t)(offsets[length] + index->count[length]);
    }
    for (unsigned s = 0; s < symbols; s++) {
        if (lengths[s]) index->symbols[offsets[lengths[s]]++] = (uint16_t)s;
    }
    uint32_t size = 1u << table_bits;
    memset(table, 0, size * sizeof(uint32_t));
    unsigned code = 0;
    unsigned position = 0;
    for (unsigned length = 1; length <= table_bits; length++) {
        for (unsigned c = 0; c < index->count[length]; c++, position++, code++) {
            uint32_t entry = symbol_entry(kind, index->symbols[position]) | length;
            for (uint32_t i = reverse_bits(code, length); i < size; i += 1u << length) {
                table[i] = entry;
            }
        }
        code <<= 1;
    }
    return PQR_OK;
}

static int decode_slow(uint32_t bitbuf, const code_index *index, unsigned *length)
{
    int32_t code = 0;
    int32_t first = 0;
    int32_t position = 0;
    for (unsigned bits = 1; bits <= MAX_BITS; bits++) {
        code |= (int32_t)((bitbuf >> (bits - 1)) & 1u);
        int32_t count = index->count[bits];
        if (code - count < first) {
            *length = bits;
            return index->symbols[position + (code - first)];
        }
        position += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    return -1;
}

static inline pqr_status decode_entry(bit_reader *reader, const uint32_t *table, unsigned table_bits,
                                      const code_index *index, alphabet kind, uint32_t *entry)
{
    uint32_t value = table[peek(reader, table_bits)];
    if ((value & 0xFFu) == 0) {
        unsigned length;
        int symbol = decode_slow(reader->bitbuf, index, &length);
        if (symbol < 0) return PQR_ERR_FORMAT;
        value = symbol_entry(kind, (unsigned)symbol) | length;
    }
    consume(reader, value & 0xFFu);
    *entry = value;
    return PQR_OK;
}

static pqr_status read_dynamic(inflate_workspace *work, bit_reader *reader)
{
    refill(reader);
    unsigned litlen_count = take(reader, 5) + 257;
    unsigned dist_count = take(reader, 5) + 1;
    unsigned codelen_count = take(reader, 4) + 4;
    if (litlen_count > 286 || dist_count > 30) {
        return PQR_ERR_FORMAT;
    }
    uint8_t codelen_lengths[CODELEN_SYMBOLS] = { 0 };
    for (unsigned i = 0; i < codelen_count; i++) {
        if (reader->bitcount < 3) refill(reader);
        codelen_lengths[codelen_order[i]] = (uint8_t)take(reader, 3);
    }
    pqr_status status = build_code(work->dist_table, CODELEN_BITS, &work->dist, codelen_lengths, CODELEN_SYMBOLS,
                                   ALPHABET_CODELEN);
    if (status != PQR_OK) return status;
    unsigned total = litlen_count + dist_count;
    unsigned filled = 0;
    while (filled < total) {
        if (reader->bitcount < 14) refill(reader);
        uint32_t entry = work->dist_table[peek(reader, CODELEN_BITS)];
        if ((entry & 0xFFu) == 0) return PQR_ERR_FORMAT;
        consume(reader, entry & 0xFFu);
        unsigned symbol = entry >> 16;
        if (symbol < 16) {
            work->lengths[filled++] = (uint8_t)symbol;
            continue;
        }
        uint8_t value = 0;
        unsigned repeat;
        if (symbol == 16) {
            if (filled == 0) return PQR_ERR_FORMAT;
            value = work->lengths[filled - 1];
            repeat = 3 + take(reader, 2);
        } else if (symbol == 17) {
            repeat = 3 + take(reader, 3);
        } else {
            repeat = 11 + take(reader, 7);
        }
        if (filled + repeat > total) return PQR_ERR_FORMAT;
        memset(work->lengths + filled, value, repeat);
        filled += repeat;
    }
    if (work->lengths[256] == 0) {
        return PQR_ERR_FORMAT;
    }
    status = build_code(work->litlen_table, LITLEN_BITS, &work->litlen, work->lengths, litlen_count, ALPHABET_LITLEN);
    if (status != PQR_OK) return status;
    return build_code(work->dist_table, DIST_BITS, &work->dist, work->lengths + litlen_count, dist_count,
                      ALPHABET_DIST);
}

static pqr_status build_fixed(inflate_workspace *work)
{
    uint8_t *lengths = work->lengths;
    memset(lengths, 8, 144);
    memset(lengths + 144, 9, 112);
    memset(lengths + 256, 7, 24);
    memset(lengths + 280, 8, 8);
    memset(lengths + LITLEN_SYMBOLS, 5, DIST_SYMBOLS);
    pqr_status status = build_code(work->litlen_table, LITLEN_BITS, &work->litlen, lengths, LITLEN_SYMBOLS,
                                   ALPHABET_LITLEN);
    if (status != PQR_OK) return status;
    return build_code(work->dist_table, DIST_BITS, &work->dist, lengths + LITLEN_SYMBOLS, DIST_SYMBOLS,
                      ALPHABET_DIST);
}

static void copy_match(uint8_t *op, size_t distance, size_t length, size_t room)
{
    const uint8_t *from = op - distance;
    if (distance >= 8 && length <= 16 && room >= 16) {
        pqr_copy8(op, from);
        if (length > 8) pqr_copy8(op + 8, from + 8);
        return;
    }
    if (room >= length + 8) {
        pqr_copy_match(op, distance, length);
        return;
    }
    for (size_t i = 0; i < length; i++) {
        op[i] = from[i];
    }
}

static pqr_status inflate_codes(const inflate_workspace *work, bit_reader *stream, uint8_t *start, uint8_t **cursor,
                                uint8_t *end)
{
    bit_reader reader = *stream;
    uint8_t *op = *cursor;
    for (;;) {
        if (reader.bitcount < 20) refill(&reader);
        uint32_t entry = work->litlen_table[peek(&reader, LITLEN_BITS)];
        if ((int32_t)entry < 0) {
            if (op == end) return PQR_ERR_FORMAT;
            consume(&reader, entry & 0xFFu);
            *op++ = (uint8_t)(entry >> 8);
            continue;
        }
        if ((entry & 0xFFu) == 0) {
            unsigned length;
            int symbol = decode_slow(reader.bitbuf, &work->litlen, &length);
            if (symbol < 0) return PQR_ERR_FORMAT;
            entry = symbol_entry(ALPHABET_LITLEN, (unsigned)symbol) | length;
        }
        consume(&reader, entry & 0xFFu);
        if ((int32_t)entry < 0) {
            if (op == end) return PQR_ERR_FORMAT;
            *op++ = (uint8_t)(entry >> 8);
            continue;
        }
        unsigned kind = (entry >> 8) & 0xFFu;
        if (kind & KIND_LENGTH) {
            size_t length = (entry >> 16) + take(&reader, kind & 0x3Fu);
            if (reader.bitcount < 15) refill(&reader);
            uint32_t distance_entry;
            if (decode_entry(&reader, work->dist_table, DIST_BITS, &work->dist, ALPHABET_DIST, &distance_entry)
                != PQR_OK) {
                return PQR_ERR_FORMAT;
            }
            unsigned extra = (distance_entry >> 8) & 0xFFu;
            if (extra & KIND_DISTANCE_INVALID) return PQR_ERR_FORMAT;
            if (reader.bitcount < extra) refill(&reader);
            size_t distance = (distance_entry >> 16) + take(&reader, extra);
            size_t room = (size_t)(end - op);
            if (distance > (size_t)(op - start) || length > room) {
                return PQR_ERR_FORMAT;
            }
            copy_match(op, distance, length, room);
            op += length;
            continue;
        }
        if (kind == KIND_END) break;
        return PQR_ERR_FORMAT;
    }
    *stream = reader;
    *cursor = op;
    return PQR_OK;
}

static pqr_status inflate_stored(bit_reader *reader, uint8_t **cursor, uint8_t *end)
{
    consume(reader, reader->bitcount & 7u);
    if (reader->bitcount < 16) refill(reader);
    uint32_t length = take(reader, 16);
    if (reader->bitcount < 16) refill(reader);
    uint32_t inverse = take(reader, 16);
    if (length != (~inverse & 0xFFFFu)) {
        return PQR_ERR_FORMAT;
    }
    size_t buffered = reader->bitcount >> 3;
    if (reader->overrun > buffered) {
        return PQR_ERR_FORMAT;
    }
    reader->in -= buffered - reader->overrun;
    reader->overrun = 0;
    reader->bitbuf = 0;
    reader->bitcount = 0;
    if ((size_t)(reader->end - reader->in) < length || (size_t)(end - *cursor) < length) {
        return PQR_ERR_FORMAT;
    }
    memcpy(*cursor, reader->in, length);
    reader->in += length;
    *cursor += length;
    return PQR_OK;
}

size_t pqr_inflate_workspace(void)
{
    return sizeof(inflate_workspace);
}

pqr_status pqr_inflate(const uint8_t *input, size_t input_length, size_t *consumed, uint8_t *output,
                       size_t output_length, size_t *produced, void *workspace)
{
    inflate_workspace *work = workspace;
    bit_reader reader = { input, input + input_length, 0, 0, 0 };
    uint8_t *op = output;
    uint8_t *end = output + output_length;
    bool last = false;
    while (!last) {
        if (reader.bitcount < 3) refill(&reader);
        last = take(&reader, 1);
        unsigned type = take(&reader, 2);
        pqr_status status;
        if (type == 0) {
            status = inflate_stored(&reader, &op, end);
        } else if (type == 1) {
            status = build_fixed(work);
            if (status == PQR_OK) status = inflate_codes(work, &reader, output, &op, end);
        } else if (type == 2) {
            status = read_dynamic(work, &reader);
            if (status == PQR_OK) status = inflate_codes(work, &reader, output, &op, end);
        } else {
            status = PQR_ERR_FORMAT;
        }
        if (status != PQR_OK) {
            return status;
        }
    }
    size_t buffered = reader.bitcount >> 3;
    if (reader.overrun > buffered) {
        return PQR_ERR_FORMAT;
    }
    *consumed = (size_t)(reader.in - input) - (buffered - reader.overrun);
    *produced = (size_t)(op - output);
    return PQR_OK;
}
