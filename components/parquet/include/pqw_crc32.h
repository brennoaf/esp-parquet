#ifndef PQW_CRC32_H
#define PQW_CRC32_H

#include <stddef.h>
#include <stdint.h>

uint32_t pqw_crc32_update(uint32_t crc, const uint8_t *data, size_t length);

#endif
