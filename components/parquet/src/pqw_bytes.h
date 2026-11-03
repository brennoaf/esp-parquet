#ifndef PQW_BYTES_H
#define PQW_BYTES_H

#include <stddef.h>
#include <stdint.h>

#define PQW_VARINT_MAX 10u

static inline uint32_t pqw_load32(const uint8_t *in)
{
    uint32_t value;
    __builtin_memcpy(&value, in, sizeof(value));
    return value;
}

static inline void pqw_store32(uint8_t *out, uint32_t value)
{
    __builtin_memcpy(out, &value, sizeof(value));
}

static inline void pqw_move_down(uint8_t *destination, const uint8_t *source, size_t length)
{
    size_t i = 0;
    for (; i + 4 <= length; i += 4) {
        pqw_store32(destination + i, pqw_load32(source + i));
    }
    for (; i < length; i++) {
        destination[i] = source[i];
    }
}

static inline size_t pqw_put_varint(uint8_t *out, uint64_t value)
{
    size_t length = 0;
    while (value >= 0x80u) {
        out[length++] = (uint8_t)(value | 0x80u);
        value >>= 7;
    }
    out[length++] = (uint8_t)value;
    return length;
}

static inline uint64_t pqw_zigzag(int64_t value)
{
    uint64_t bits = (uint64_t)value;
    return (bits << 1) ^ ((uint64_t)0 - (bits >> 63));
}

static inline void pqw_store_le32(uint8_t *out, uint32_t value)
{
    out[0] = (uint8_t)value;
    out[1] = (uint8_t)(value >> 8);
    out[2] = (uint8_t)(value >> 16);
    out[3] = (uint8_t)(value >> 24);
}

static inline void pqw_store_le64(uint8_t *out, uint64_t value)
{
    pqw_store_le32(out, (uint32_t)value);
    pqw_store_le32(out + 4, (uint32_t)(value >> 32));
}

static inline uint32_t pqw_load_le32(const uint8_t *in)
{
    return (uint32_t)in[0] | (uint32_t)in[1] << 8 | (uint32_t)in[2] << 16 | (uint32_t)in[3] << 24;
}

static inline unsigned pqw_bit_width(uint64_t value)
{
    return value == 0 ? 0u : 64u - (unsigned)__builtin_clzll(value);
}

#endif
