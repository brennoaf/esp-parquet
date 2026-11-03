#ifndef PQR_READER_H
#define PQR_READER_H

#include "pqr.h"

typedef struct {
    pqr_row_group_info info;
    pqr_chunk_info *chunks;
    uint32_t chunk_count;
} pqr_row_group_entry;

struct pqr_reader {
    pqr_source source;
    int64_t num_rows;
    const char *created_by;
    pqr_schema_node *schema;
    uint32_t schema_count;
    pqr_column_info *columns;
    uint32_t column_count;
    pqr_row_group_entry *row_groups;
    uint32_t row_group_count;
};

#define PQR_MIN_OFFSET 4

static inline int64_t pqr_chunk_start(const pqr_chunk_info *chunk)
{
    bool dictionary = chunk->dictionary_page_offset >= PQR_MIN_OFFSET;
    if (dictionary && (chunk->data_page_offset < PQR_MIN_OFFSET || chunk->dictionary_page_offset < chunk->data_page_offset)) {
        return chunk->dictionary_page_offset;
    }
    return chunk->data_page_offset;
}

#endif
