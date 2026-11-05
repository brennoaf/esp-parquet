#include "pqr_rle.h"

#include <string.h>

#include "pqr_internal.h"

#define LEVEL_CHUNK 64u
#define GROUP_BYTES_MAX (64u + 8u)

static inline __attribute__((always_inline)) void unpack_small(const uint8_t *restrict in, uint32_t *restrict out,
                                                               unsigned width)
{
    uint32_t mask = (1u << width) - 1u;
    uint32_t word = pqr_load32(in);
#pragma GCC unroll 8
    for (unsigned i = 0; i < PQR_RLE_GROUP; i++) {
        out[i] = (word >> (i * width)) & mask;
    }
}

static inline __attribute__((always_inline)) void unpack_medium(const uint8_t *restrict in, uint32_t *restrict out,
                                                                unsigned width)
{
    uint32_t mask = (1u << width) - 1u;
#pragma GCC unroll 8
    for (unsigned i = 0; i < PQR_RLE_GROUP; i++) {
        unsigned bit = i * width;
        out[i] = (pqr_load32(in + (bit >> 3)) >> (bit & 7u)) & mask;
    }
}

static inline __attribute__((always_inline)) void unpack_large(const uint8_t *restrict in, uint32_t *restrict out,
                                                               unsigned width)
{
    uint64_t mask = (UINT64_C(1) << width) - 1u;
#pragma GCC unroll 8
    for (unsigned i = 0; i < PQR_RLE_GROUP; i++) {
        unsigned bit = i * width;
        out[i] = (uint32_t)((pqr_load64(in + (bit >> 3)) >> (bit & 7u)) & mask);
    }
}

static void unpack_wide(const uint8_t *in, unsigned width, uint32_t *out, size_t groups)
{
    uint64_t mask = width >= 32 ? UINT32_MAX : (UINT64_C(1) << width) - 1u;
    for (size_t g = 0; g < groups; g++, in += width, out += PQR_RLE_GROUP) {
        for (unsigned i = 0; i < PQR_RLE_GROUP; i++) {
            unsigned bit = i * width;
            out[i] = (uint32_t)((pqr_load64(in + (bit >> 3)) >> (bit & 7u)) & mask);
        }
    }
}

#define UNPACK_SMALL(w) \
    case w: \
        for (size_t g = 0; g < groups; g++) unpack_small(in + g * w, out + g * PQR_RLE_GROUP, w); \
        return;

#define UNPACK_LARGE(w) \
    case w: \
        for (size_t g = 0; g < groups; g++) unpack_large(in + g * w, out + g * PQR_RLE_GROUP, w); \
        return;

#define UNPACK_MEDIUM(w) \
    case w: \
        for (size_t g = 0; g < groups; g++) unpack_medium(in + g * w, out + g * PQR_RLE_GROUP, w); \
        return;

void pqr_unpack(const uint8_t *in, unsigned width, uint32_t *out, size_t groups)
{
    switch (width) {
    case 0:
        memset(out, 0, groups * PQR_RLE_GROUP * sizeof(uint32_t));
        return;
    UNPACK_SMALL(1) UNPACK_SMALL(2) UNPACK_SMALL(3) UNPACK_SMALL(4)
    UNPACK_MEDIUM(5) UNPACK_MEDIUM(6) UNPACK_MEDIUM(7) UNPACK_MEDIUM(8)
    UNPACK_MEDIUM(9) UNPACK_MEDIUM(10) UNPACK_MEDIUM(11) UNPACK_MEDIUM(12)
    UNPACK_MEDIUM(13) UNPACK_MEDIUM(14) UNPACK_MEDIUM(15) UNPACK_MEDIUM(16)
    UNPACK_MEDIUM(17) UNPACK_MEDIUM(18) UNPACK_MEDIUM(19) UNPACK_MEDIUM(20)
    UNPACK_MEDIUM(21) UNPACK_MEDIUM(22) UNPACK_MEDIUM(23) UNPACK_MEDIUM(24)
    UNPACK_LARGE(25) UNPACK_LARGE(26) UNPACK_LARGE(27) UNPACK_LARGE(28)
    UNPACK_LARGE(29) UNPACK_LARGE(30) UNPACK_LARGE(31)
    case 32:
        memcpy(out, in, groups * PQR_RLE_GROUP * sizeof(uint32_t));
        return;
    default:
        unpack_wide(in, width, out, groups);
        return;
    }
}

void pqr_rle_init(pqr_rle *rle, const uint8_t *pos, const uint8_t *end, unsigned width)
{
    memset(rle, 0, sizeof(*rle));
    rle->pos = pos;
    rle->end = end;
    rle->width = width;
    rle->mask = width >= 32 ? UINT32_MAX : (1u << width) - 1u;
}

static void unpack_last_group(pqr_rle *rle)
{
    size_t available = (size_t)(rle->end - rle->literal_data);
    if (available >= rle->width) {
        pqr_unpack(rle->literal_data, rle->width, rle->buffer, 1);
        return;
    }
    uint8_t group[GROUP_BYTES_MAX] = { 0 };
    memcpy(group, rle->literal_data, available);
    pqr_unpack(group, rle->width, rle->buffer, 1);
}

static bool next_run(pqr_rle *rle)
{
    while (rle->pos < rle->end) {
        uint64_t header = 0;
        unsigned shift = 0;
        uint8_t byte;
        do {
            if (rle->pos >= rle->end || shift > 63) return false;
            byte = *rle->pos++;
            header |= (uint64_t)(byte & 0x7Fu) << shift;
            shift += 7;
        } while (byte & 0x80u);
        if (header & 1u) {
            uint64_t groups = header >> 1;
            size_t available = (size_t)(rle->end - rle->pos);
            size_t bytes = groups * rle->width > available ? available : (size_t)(groups * rle->width);
            uint64_t count = rle->width == 0 ? groups * PQR_RLE_GROUP : (uint64_t)bytes * 8 / rle->width;
            if (count > groups * PQR_RLE_GROUP) count = groups * PQR_RLE_GROUP;
            if (count == 0) continue;
            rle->literal = count > UINT32_MAX ? UINT32_MAX : (uint32_t)count;
            rle->literal_data = rle->pos;
            rle->pos += bytes;
            return true;
        }
        size_t bytes = (rle->width + 7u) / 8u;
        if ((size_t)(rle->end - rle->pos) < bytes) return false;
        uint32_t value = 0;
        for (size_t i = 0; i < bytes; i++) value |= (uint32_t)rle->pos[i] << (8 * i);
        rle->pos += bytes;
        uint64_t count = header >> 1;
        if (count == 0) continue;
        rle->repeat = count > UINT32_MAX ? UINT32_MAX : (uint32_t)count;
        rle->value = value & rle->mask;
        return true;
    }
    return false;
}

pqr_rle_span pqr_rle_take(pqr_rle *rle, uint32_t *out, size_t max)
{
    for (;;) {
        if (rle->buffer_index < rle->buffered) {
            size_t count = (size_t)(rle->buffered - rle->buffer_index);
            if (count > max) count = max;
            memcpy(out, rle->buffer + rle->buffer_index, count * sizeof(uint32_t));
            rle->buffer_index = (uint8_t)(rle->buffer_index + count);
            return (pqr_rle_span){ count, false, 0 };
        }
        if (rle->repeat > 0) {
            size_t count = rle->repeat < max ? rle->repeat : max;
            rle->repeat -= (uint32_t)count;
            return (pqr_rle_span){ count, true, rle->value };
        }
        if (rle->literal > 0) {
            if (rle->literal >= PQR_RLE_GROUP && max >= PQR_RLE_GROUP) {
                size_t groups = (rle->literal < max ? rle->literal : max) / PQR_RLE_GROUP;
                pqr_unpack(rle->literal_data, rle->width, out, groups);
                rle->literal_data += groups * rle->width;
                rle->literal -= (uint32_t)(groups * PQR_RLE_GROUP);
                return (pqr_rle_span){ groups * PQR_RLE_GROUP, false, 0 };
            }
            unpack_last_group(rle);
            rle->literal_data += rle->width;
            rle->buffered = (uint8_t)(rle->literal < PQR_RLE_GROUP ? rle->literal : PQR_RLE_GROUP);
            rle->literal -= rle->buffered;
            rle->buffer_index = 0;
            continue;
        }
        if (max == 0 || !next_run(rle)) {
            return (pqr_rle_span){ 0, false, 0 };
        }
    }
}

size_t pqr_rle_read32(pqr_rle *rle, uint32_t *out, size_t count)
{
    size_t done = 0;
    while (done < count) {
        pqr_rle_span span = pqr_rle_take(rle, out + done, count - done);
        if (span.count == 0) break;
        if (span.run) {
            for (size_t i = 0; i < span.count; i++) out[done + i] = span.value;
        }
        done += span.count;
    }
    return done;
}

size_t pqr_rle_read_levels(pqr_rle *rle, uint16_t *out, size_t count, uint16_t max_level, size_t *present)
{
    uint32_t chunk[LEVEL_CHUNK];
    size_t done = 0;
    size_t defined = 0;
    uint32_t peak = 0;
    while (done < count) {
        size_t want = count - done < LEVEL_CHUNK ? count - done : LEVEL_CHUNK;
        pqr_rle_span span = pqr_rle_take(rle, chunk, want);
        if (span.count == 0) break;
        if (span.run) {
            uint16_t value = (uint16_t)span.value;
            for (size_t i = 0; i < span.count; i++) out[done + i] = value;
            if (value == max_level) defined += span.count;
            peak = value > peak ? value : peak;
        } else {
            for (size_t i = 0; i < span.count; i++) {
                uint16_t value = (uint16_t)chunk[i];
                out[done + i] = value;
                defined += value == max_level;
            }
            if (max_level != rle->mask) {
                for (size_t i = 0; i < span.count; i++) {
                    peak = chunk[i] > peak ? chunk[i] : peak;
                }
            }
        }
        done += span.count;
    }
    if (peak > max_level) {
        return 0;
    }
    *present += defined;
    return done;
}
