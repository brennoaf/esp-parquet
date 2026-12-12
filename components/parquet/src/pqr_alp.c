#include "pqr_internal.h"

#include <string.h>

#define ALP_HEADER_BYTES 7u
#define ALP_OFFSET_BYTES 4u
#define ALP_MIN_LOG_VECTOR 3u
#define ALP_MAX_LOG_VECTOR 15u
#define ALP_FLOAT_MAX_EXPONENT 10u
#define ALP_DOUBLE_MAX_EXPONENT 18u
#define ALP_INFO_BYTES 4u
#define ALP_FLOAT_FOR_BYTES 5u
#define ALP_DOUBLE_FOR_BYTES 9u

static const float float_powers[ALP_FLOAT_MAX_EXPONENT + 1u] = {
    1e0f, 1e1f, 1e2f, 1e3f, 1e4f, 1e5f, 1e6f, 1e7f, 1e8f, 1e9f, 1e10f,
};
static const float float_inverse_powers[ALP_FLOAT_MAX_EXPONENT + 1u] = {
    1e0f, 1e-1f, 1e-2f, 1e-3f, 1e-4f, 1e-5f, 1e-6f, 1e-7f, 1e-8f, 1e-9f, 1e-10f,
};
static const double double_powers[ALP_DOUBLE_MAX_EXPONENT + 1u] = {
    1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18,
};
static const double double_inverse_powers[ALP_DOUBLE_MAX_EXPONENT + 1u] = {
    1e0, 1e-1, 1e-2, 1e-3, 1e-4, 1e-5, 1e-6, 1e-7, 1e-8, 1e-9, 1e-10, 1e-11, 1e-12, 1e-13, 1e-14, 1e-15, 1e-16, 1e-17, 1e-18,
};

typedef struct {
    const uint8_t *next;
    uint64_t accumulator;
    unsigned bits;
} bit_cursor;

static inline uint32_t take_low(bit_cursor *cursor, unsigned width)
{
    while (cursor->bits < width) {
        cursor->accumulator |= (uint64_t)*cursor->next++ << cursor->bits;
        cursor->bits += 8u;
    }
    uint32_t value = (uint32_t)cursor->accumulator & (uint32_t)(((uint64_t)1 << width) - 1u);
    cursor->accumulator >>= width;
    cursor->bits -= width;
    return value;
}

static inline uint64_t take_bits(bit_cursor *cursor, unsigned width)
{
    if (width <= 32u) {
        return take_low(cursor, width);
    }
    uint64_t low = take_low(cursor, 32u);
    return low | (uint64_t)take_low(cursor, width - 32u) << 32;
}

static uint16_t load16(const uint8_t *in)
{
    return (uint16_t)(in[0] | in[1] << 8);
}

static uint64_t load64(const uint8_t *in)
{
    return (uint64_t)pqr_load32(in) | (uint64_t)pqr_load32(in + 4) << 32;
}

static pqr_status decode_vector(const uint8_t *vector, const uint8_t *end, uint32_t count, bool wide, uint8_t *out)
{
    size_t for_bytes = wide ? ALP_DOUBLE_FOR_BYTES : ALP_FLOAT_FOR_BYTES;
    size_t width = wide ? sizeof(double) : sizeof(float);
    if ((size_t)(end - vector) < ALP_INFO_BYTES + for_bytes) {
        return PQR_ERR_FORMAT;
    }
    unsigned exponent = vector[0];
    unsigned factor = vector[1];
    uint32_t exceptions = load16(vector + 2);
    unsigned max_exponent = wide ? ALP_DOUBLE_MAX_EXPONENT : ALP_FLOAT_MAX_EXPONENT;
    unsigned bit_width = vector[ALP_INFO_BYTES + for_bytes - 1u];
    if (exponent > max_exponent || factor > max_exponent || bit_width > width * 8u || exceptions > count) {
        return PQR_ERR_FORMAT;
    }
    const uint8_t *packed = vector + ALP_INFO_BYTES + for_bytes;
    size_t packed_bytes = ((size_t)count * bit_width + 7u) / 8u;
    size_t exception_bytes = (size_t)exceptions * (sizeof(uint16_t) + width);
    if ((size_t)(end - packed) < packed_bytes + exception_bytes) {
        return PQR_ERR_FORMAT;
    }
    bit_cursor cursor = { packed, 0, 0 };
    if (wide) {
        uint64_t reference = load64(vector + ALP_INFO_BYTES);
        double multiply = double_powers[factor];
        double inverse = double_inverse_powers[exponent];
        for (uint32_t i = 0; i < count; i++) {
            int64_t encoded = (int64_t)(take_bits(&cursor, bit_width) + reference);
            double value = (double)encoded * multiply * inverse;
            memcpy(out + (size_t)i * sizeof(value), &value, sizeof(value));
        }
    } else {
        uint32_t reference = pqr_load32(vector + ALP_INFO_BYTES);
        float multiply = float_powers[factor];
        float inverse = float_inverse_powers[exponent];
        for (uint32_t i = 0; i < count; i++) {
            int32_t encoded = (int32_t)(take_low(&cursor, bit_width) + reference);
            float value = (float)encoded * multiply * inverse;
            memcpy(out + (size_t)i * sizeof(value), &value, sizeof(value));
        }
    }
    const uint8_t *positions = packed + packed_bytes;
    const uint8_t *values = positions + (size_t)exceptions * sizeof(uint16_t);
    for (uint32_t e = 0; e < exceptions; e++) {
        uint32_t position = load16(positions + (size_t)e * sizeof(uint16_t));
        if (position >= count) {
            return PQR_ERR_FORMAT;
        }
        memcpy(out + position * width, values + e * width, width);
    }
    return PQR_OK;
}

pqr_status pqr_alp_decode(const uint8_t *start, const uint8_t *end, bool wide, uint8_t *out, size_t capacity_values, size_t *decoded)
{
    size_t length = (size_t)(end - start);
    if (length < ALP_HEADER_BYTES || start[0] != 0u || start[1] != 0u) {
        return PQR_ERR_FORMAT;
    }
    unsigned log_vector = start[2];
    if (log_vector < ALP_MIN_LOG_VECTOR || log_vector > ALP_MAX_LOG_VECTOR) {
        return PQR_ERR_FORMAT;
    }
    uint32_t elements = pqr_load32(start + 3);
    if (elements > capacity_values) {
        return PQR_ERR_FORMAT;
    }
    uint32_t vector_values = 1u << log_vector;
    uint32_t vectors = (uint32_t)(((uint64_t)elements + vector_values - 1u) >> log_vector);
    const uint8_t *offsets = start + ALP_HEADER_BYTES;
    if ((length - ALP_HEADER_BYTES) / ALP_OFFSET_BYTES < vectors) {
        return PQR_ERR_FORMAT;
    }
    size_t base = ALP_HEADER_BYTES;
    size_t limit = length - base;
    size_t width = wide ? sizeof(double) : sizeof(float);
    for (uint32_t v = 0; v < vectors; v++) {
        uint32_t offset = pqr_load32(offsets + (size_t)v * ALP_OFFSET_BYTES);
        if (offset > limit) {
            return PQR_ERR_FORMAT;
        }
        uint32_t first = v << log_vector;
        uint32_t remaining = elements - first;
        uint32_t count = remaining < vector_values ? remaining : vector_values;
        pqr_status status = decode_vector(offsets + offset, end, count, wide, out + (size_t)first * width);
        if (status != PQR_OK) {
            return status;
        }
    }
    *decoded = elements;
    return PQR_OK;
}
