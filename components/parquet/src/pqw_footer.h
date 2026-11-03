#ifndef PQW_FOOTER_H
#define PQW_FOOTER_H

#include <stddef.h>
#include <stdint.h>

#include "pqw.h"

#define PQW_RECORD_SCHEMA 'S'
#define PQW_RECORD_ROW_GROUP 'R'
#define PQW_RECORD_HEADER_SIZE 9u
#define PQW_RECORD_TRAILER_SIZE 4u
#define PQW_MAX_CREATED_BY 255u

size_t pqw_journal_seal(uint8_t *record, uint8_t kind, uint32_t aux, size_t payload_length);
pqw_status pqw_journal_append(const pqw_journal *journal, uint8_t kind, uint32_t aux,
                              const uint8_t *first, size_t first_length,
                              const uint8_t *second, size_t second_length);
pqw_status pqw_footer_write(const pqw_sink *data, const pqw_journal *journal, uint8_t *scratch, size_t scratch_size);

#endif
