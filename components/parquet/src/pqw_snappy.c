#include "pqw_snappy.h"

#include <string.h>

#include "pqw_bytes.h"

#define SNAPPY_BLOCK_SIZE 65536u
#define SNAPPY_INPUT_MARGIN 15u
#define SNAPPY_SHORT_LITERAL 16u
#define SNAPPY_MIN_TABLE_BITS 8u

static uint32_t hash32(uint32_t bytes, unsigned shift)
{
    return (bytes * 0x1e35a7bdu) >> shift;
}

static uint8_t *emit_literal(uint8_t *out, const uint8_t *literal, size_t length, const uint8_t *input_end)
{
    size_t n = length - 1;
    if (n < 60) {
        *out++ = (uint8_t)(n << 2);
        if (length <= SNAPPY_SHORT_LITERAL && literal + SNAPPY_SHORT_LITERAL <= input_end) {
            pqw_store32(out, pqw_load32(literal));
            pqw_store32(out + 4, pqw_load32(literal + 4));
            pqw_store32(out + 8, pqw_load32(literal + 8));
            pqw_store32(out + 12, pqw_load32(literal + 12));
            return out + length;
        }
    } else if (n < 256) {
        *out++ = 60u << 2;
        *out++ = (uint8_t)n;
    } else {
        *out++ = 61u << 2;
        *out++ = (uint8_t)n;
        *out++ = (uint8_t)(n >> 8);
    }
    memcpy(out, literal, length);
    return out + length;
}

static uint8_t *emit_copy_upto64(uint8_t *out, size_t offset, size_t length)
{
    if (length < 12 && offset < 2048) {
        *out++ = (uint8_t)(1u + ((length - 4) << 2) + ((offset >> 8) << 5));
        *out++ = (uint8_t)offset;
    } else {
        *out++ = (uint8_t)(2u + ((length - 1) << 2));
        *out++ = (uint8_t)offset;
        *out++ = (uint8_t)(offset >> 8);
    }
    return out;
}

static uint8_t *emit_copy(uint8_t *out, size_t offset, size_t length)
{
    while (length >= 68) {
        out = emit_copy_upto64(out, offset, 64);
        length -= 64;
    }
    if (length > 64) {
        out = emit_copy_upto64(out, offset, 60);
        length -= 60;
    }
    return emit_copy_upto64(out, offset, length);
}

static size_t match_length(const uint8_t *candidate, const uint8_t *current, const uint8_t *limit)
{
    const uint8_t *start = current;
    while (current + 4 <= limit) {
        uint32_t difference = pqw_load32(candidate) ^ pqw_load32(current);
        if (difference != 0) {
            return (size_t)(current - start) + ((unsigned)__builtin_ctz(difference) >> 3);
        }
        candidate += 4;
        current += 4;
    }
    while (current < limit && *candidate == *current) {
        candidate++;
        current++;
    }
    return (size_t)(current - start);
}

static unsigned table_bits(size_t length)
{
    unsigned bits = SNAPPY_MIN_TABLE_BITS;
    while (bits < PQW_SNAPPY_TABLE_BITS && ((size_t)1 << bits) < length) {
        bits++;
    }
    return bits;
}

static uint8_t *compress_block(const uint8_t *input, size_t length, uint8_t *out, uint16_t *table)
{
    const uint8_t *end = input + length;
    if (length < SNAPPY_INPUT_MARGIN) {
        return length == 0 ? out : emit_literal(out, input, length, end);
    }
    unsigned bits = table_bits(length);
    unsigned shift = 32u - bits;
    memset(table, 0, ((size_t)1 << bits) * sizeof(uint16_t));

    const uint8_t *ip_limit = end - SNAPPY_INPUT_MARGIN;
    const uint8_t *next_emit = input;
    const uint8_t *ip = input + 1;
    uint32_t next_hash = hash32(pqw_load32(ip), shift);

    for (;;) {
        uint32_t skip = 32;
        const uint8_t *next_ip = ip;
        const uint8_t *candidate;
        do {
            ip = next_ip;
            uint32_t hash = next_hash;
            next_ip = ip + (skip++ >> 5);
            if (next_ip > ip_limit) {
                goto remainder;
            }
            next_hash = hash32(pqw_load32(next_ip), shift);
            candidate = input + table[hash];
            table[hash] = (uint16_t)(ip - input);
        } while (pqw_load32(ip) != pqw_load32(candidate));

        out = emit_literal(out, next_emit, (size_t)(ip - next_emit), end);

        do {
            const uint8_t *base = ip;
            size_t matched = 4 + match_length(candidate + 4, ip + 4, end);
            ip += matched;
            out = emit_copy(out, (size_t)(base - candidate), matched);
            next_emit = ip;
            if (ip >= ip_limit) {
                goto remainder;
            }
            table[hash32(pqw_load32(ip - 1), shift)] = (uint16_t)(ip - 1 - input);
            uint32_t current_hash = hash32(pqw_load32(ip), shift);
            candidate = input + table[current_hash];
            table[current_hash] = (uint16_t)(ip - input);
        } while (pqw_load32(ip) == pqw_load32(candidate));

        ip++;
        next_hash = hash32(pqw_load32(ip), shift);
    }

remainder:
    if (next_emit < end) {
        out = emit_literal(out, next_emit, (size_t)(end - next_emit), end);
    }
    return out;
}

size_t pqw_snappy_max_compressed_length(size_t length)
{
    return 32 + length + length / 6 + SNAPPY_SHORT_LITERAL;
}

size_t pqw_snappy_compress(const uint8_t *input, size_t length, uint8_t *output, uint16_t *table)
{
    uint8_t *out = output + pqw_put_varint(output, length);
    for (size_t offset = 0; offset < length; offset += SNAPPY_BLOCK_SIZE) {
        size_t block = length - offset < SNAPPY_BLOCK_SIZE ? length - offset : SNAPPY_BLOCK_SIZE;
        out = compress_block(input + offset, block, out, table);
    }
    return (size_t)(out - output);
}
