#ifndef PQW_SNAPPY_H
#define PQW_SNAPPY_H

#include <stddef.h>
#include <stdint.h>

#define PQW_SNAPPY_TABLE_BITS 12u
#define PQW_SNAPPY_TABLE_ENTRIES (1u << PQW_SNAPPY_TABLE_BITS)

size_t pqw_snappy_max_compressed_length(size_t length);
size_t pqw_snappy_compress(const uint8_t *input, size_t length, uint8_t *output, uint16_t *table);

#endif
