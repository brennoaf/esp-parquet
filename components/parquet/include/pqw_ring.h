#ifndef PQW_RING_H
#define PQW_RING_H

#include "pqw.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *partition_label;
    uint32_t segment_bytes;
    uint32_t journal_bytes;
    const pqw_column *columns;
    size_t column_count;
    size_t page_capacity;
    uint32_t max_rows_per_group;
    uint32_t row_groups_per_sync;
    const char *created_by;
} pqw_ring_config;

typedef struct {
    uint32_t current_sequence;
    uint32_t segment_count;
    uint32_t files_closed;
    uint32_t files_recovered;
    uint32_t files_discarded;
    uint64_t rows_recovered;
    uint64_t rows_closed;
    uint64_t rows_committed_current;
    uint32_t rows_buffered_current;
    uint32_t segment_index;
    uint64_t data_position;
    uint64_t journal_position;
} pqw_ring_stats;

typedef struct {
    bool valid;
    bool finalized;
    uint32_t sequence;
    uint32_t segment_bytes;
    uint64_t file_offset;
    uint64_t file_size;
} pqw_ring_segment_info;

typedef struct pqw_ring pqw_ring;

size_t pqw_ring_memory_size(const pqw_ring_config *config);
pqw_status pqw_ring_open(pqw_ring **ring, const pqw_ring_config *config, void *memory, size_t memory_size);
pqw_status pqw_ring_write_rows(pqw_ring *ring, const pqw_value *rows, size_t row_count);
pqw_status pqw_ring_write_rows_nullable(pqw_ring *ring, const pqw_value *rows, const uint8_t *present, size_t row_count);
pqw_status pqw_ring_flush(pqw_ring *ring);
pqw_status pqw_ring_rotate(pqw_ring *ring);
pqw_status pqw_ring_close(pqw_ring *ring);
void pqw_ring_abandon(pqw_ring *ring);
pqw_ring_stats pqw_ring_get_stats(const pqw_ring *ring);
pqw_status pqw_ring_segment_at(const char *partition_label, uint32_t segment_bytes, uint32_t index, pqw_ring_segment_info *info);
pqw_status pqw_ring_find_segment_bytes(const char *partition_label, uint32_t *segment_bytes);
pqw_status pqw_ring_list(const char *partition_label, uint32_t segment_bytes, pqw_ring_segment_info *files, size_t capacity, size_t *count);
pqw_status pqw_ring_erase(const char *partition_label);

#ifdef __cplusplus
}
#endif

#endif
