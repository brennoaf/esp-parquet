#ifndef PQW_LOG_H
#define PQW_LOG_H

#include "pqw.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *directory;
    const char *prefix;
    const pqw_column *columns;
    size_t column_count;
    size_t page_capacity;
    uint32_t max_rows_per_group;
    uint32_t row_groups_per_sync;
    const char *created_by;
    uint64_t max_file_bytes;
    uint64_t max_file_rows;
    uint32_t max_files;
} pqw_log_config;

typedef struct {
    uint32_t current_sequence;
    uint32_t oldest_sequence;
    uint32_t file_count;
    uint32_t files_closed;
    uint32_t files_recovered;
    uint32_t files_discarded;
    uint32_t files_deleted;
    uint64_t rows_recovered;
    uint64_t rows_closed;
    uint64_t rows_committed_current;
    uint32_t rows_buffered_current;
} pqw_log_stats;

typedef struct pqw_log pqw_log;

size_t pqw_log_memory_size(const pqw_log_config *config);
pqw_status pqw_log_open(pqw_log **log, const pqw_log_config *config, void *memory, size_t memory_size);
pqw_status pqw_log_write_rows(pqw_log *log, const pqw_value *rows, size_t row_count);
pqw_status pqw_log_write_rows_nullable(pqw_log *log, const pqw_value *rows, const uint8_t *present, size_t row_count);
pqw_status pqw_log_flush(pqw_log *log);
pqw_status pqw_log_rotate(pqw_log *log);
pqw_status pqw_log_close(pqw_log *log);
void pqw_log_abandon(pqw_log *log);
pqw_log_stats pqw_log_get_stats(const pqw_log *log);

#ifdef __cplusplus
}
#endif

#endif
