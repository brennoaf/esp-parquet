#ifndef PQR_RLE_H
#define PQR_RLE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PQR_RLE_GROUP 8u

typedef struct {
    const uint8_t *pos;
    const uint8_t *end;
    unsigned width;
    uint32_t mask;
    uint32_t repeat;
    uint32_t value;
    uint32_t literal;
    const uint8_t *literal_data;
    uint32_t buffer[PQR_RLE_GROUP];
    uint8_t buffered;
    uint8_t buffer_index;
} pqr_rle;

typedef struct {
    size_t count;
    bool run;
    uint32_t value;
} pqr_rle_span;

void pqr_unpack(const uint8_t *in, unsigned width, uint32_t *out, size_t groups);
void pqr_rle_init(pqr_rle *rle, const uint8_t *pos, const uint8_t *end, unsigned width);
pqr_rle_span pqr_rle_take(pqr_rle *rle, uint32_t *out, size_t max);
size_t pqr_rle_read32(pqr_rle *rle, uint32_t *out, size_t count);
size_t pqr_rle_read_levels(pqr_rle *rle, uint16_t *out, size_t count, uint16_t present_level, size_t *present);

#endif
