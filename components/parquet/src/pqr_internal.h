#ifndef PQR_INTERNAL_H
#define PQR_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pqr.h"

#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "pqr requires a little-endian target"
#endif

#define PQR_PADDING 16u
#define PQR_MAX_MINIBLOCKS 64u

enum {
    PQR_TC_STOP = 0,
    PQR_TC_TRUE = 1,
    PQR_TC_FALSE = 2,
    PQR_TC_BYTE = 3,
    PQR_TC_I16 = 4,
    PQR_TC_I32 = 5,
    PQR_TC_I64 = 6,
    PQR_TC_DOUBLE = 7,
    PQR_TC_BINARY = 8,
    PQR_TC_LIST = 9,
    PQR_TC_SET = 10,
    PQR_TC_MAP = 11,
    PQR_TC_STRUCT = 12,
};

enum {
    PQR_ENCODING_PLAIN = 0,
    PQR_ENCODING_PLAIN_DICTIONARY = 2,
    PQR_ENCODING_RLE = 3,
    PQR_ENCODING_BIT_PACKED = 4,
    PQR_ENCODING_DELTA_BINARY_PACKED = 5,
    PQR_ENCODING_DELTA_LENGTH_BYTE_ARRAY = 6,
    PQR_ENCODING_DELTA_BYTE_ARRAY = 7,
    PQR_ENCODING_RLE_DICTIONARY = 8,
    PQR_ENCODING_BYTE_STREAM_SPLIT = 9,
    PQR_ENCODING_ALP = 10,
};

typedef struct {
    const pqr_source *source;
    uint64_t next;
    uint64_t end;
    uint8_t *window;
    size_t capacity;
    const uint8_t *pos;
    const uint8_t *limit;
    pqr_status status;
} pqr_tin;

void pqr_tin_memory(pqr_tin *tin, const uint8_t *data, size_t length);
void pqr_tin_source(pqr_tin *tin, const pqr_source *source, uint64_t offset, uint64_t length, uint8_t *window,
                    size_t capacity);
uint8_t pqr_tin_byte(pqr_tin *tin);
uint64_t pqr_tin_varint(pqr_tin *tin);
int32_t pqr_tin_i32(pqr_tin *tin);
int64_t pqr_tin_i64(pqr_tin *tin);
bool pqr_tin_field(pqr_tin *tin, int16_t *last, uint8_t *type, int16_t *id);
uint32_t pqr_tin_list(pqr_tin *tin, uint8_t *element_type);
uint32_t pqr_tin_binary_length(pqr_tin *tin);
void pqr_tin_copy(pqr_tin *tin, uint8_t *out, size_t length);
void pqr_tin_skip_bytes(pqr_tin *tin, uint64_t length);
void pqr_tin_skip(pqr_tin *tin, uint8_t type, unsigned depth);
uint64_t pqr_tin_offset(const pqr_tin *tin);

static inline uint32_t pqr_load32(const uint8_t *in)
{
    uint32_t value;
    __builtin_memcpy(&value, in, sizeof(value));
    return value;
}

static inline uint64_t pqr_load64(const uint8_t *in)
{
    return (uint64_t)pqr_load32(in) | (uint64_t)pqr_load32(in + 4) << 32;
}

static inline void pqr_store32(uint8_t *out, uint32_t value)
{
    __builtin_memcpy(out, &value, sizeof(value));
}

static inline void pqr_copy8(uint8_t *out, const uint8_t *in)
{
    uint32_t a = pqr_load32(in);
    uint32_t b = pqr_load32(in + 4);
    pqr_store32(out, a);
    pqr_store32(out + 4, b);
}

static inline void pqr_copy16_trailing(uint8_t *out, const uint8_t *from)
{
    pqr_store32(out, pqr_load32(from));
    pqr_store32(out + 4, pqr_load32(from + 4));
    pqr_store32(out + 8, pqr_load32(from + 8));
    pqr_store32(out + 12, pqr_load32(from + 12));
}

static inline void pqr_copy_match(uint8_t *out, size_t offset, size_t length)
{
    const uint8_t *from = out - offset;
    while (length > 0 && offset < 4) {
        size_t chunk = offset < length ? offset : length;
        for (size_t i = 0; i < chunk; i++) out[i] = from[i];
        out += chunk;
        length -= chunk;
        offset <<= 1;
        from = out - offset;
    }
    if (offset >= 8) {
        for (size_t i = 0; i < length; i += 8) {
            pqr_store32(out + i, pqr_load32(from + i));
            pqr_store32(out + i + 4, pqr_load32(from + i + 4));
        }
        return;
    }
    for (size_t i = 0; i < length; i += 4) {
        pqr_store32(out + i, pqr_load32(from + i));
    }
}

static inline uint32_t pqr_load_be32(const uint8_t *in)
{
    return (uint32_t)in[0] << 24 | (uint32_t)in[1] << 16 | (uint32_t)in[2] << 8 | in[3];
}

static inline unsigned pqr_bit_width(uint32_t value)
{
    return value == 0 ? 0u : 32u - (unsigned)__builtin_clz(value);
}

size_t pqr_codec_workspace(pqr_codec codec);
pqr_status pqr_decompress(pqr_codec codec, const uint8_t *input, size_t input_length, uint8_t *output,
                          size_t output_length, void *workspace);
pqr_status pqr_snappy_decompress(const uint8_t *input, size_t input_length, uint8_t *output, size_t output_length);
pqr_status pqr_lz4_decompress(const uint8_t *input, size_t input_length, uint8_t *output, size_t output_length,
                              size_t *produced);
size_t pqr_inflate_workspace(void);
pqr_status pqr_inflate(const uint8_t *input, size_t input_length, size_t *consumed, uint8_t *output,
                       size_t output_length, size_t *produced, void *workspace);
size_t pqr_zstd_workspace(void);
pqr_status pqr_zstd_decompress(const uint8_t *input, size_t input_length, uint8_t *output, size_t output_length,
                               void *workspace);
size_t pqr_brotli_workspace(void);
pqr_status pqr_brotli_decompress(const uint8_t *input, size_t input_length, uint8_t *output, size_t output_length,
                                 void *workspace);
pqr_status pqr_alp_decode(const uint8_t *start, const uint8_t *end, bool wide, uint8_t *out, size_t capacity_values,
                          size_t *decoded);

#endif
