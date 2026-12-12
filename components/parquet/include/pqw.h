#ifndef PQW_H
#define PQW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PQW_OK = 0,
    PQW_ERR_ARGUMENT,
    PQW_ERR_MEMORY,
    PQW_ERR_IO,
    PQW_ERR_STATE,
    PQW_ERR_CORRUPT,
} pqw_status;

typedef enum {
    PQW_INT32,
    PQW_INT64,
    PQW_FLOAT,
    PQW_DOUBLE,
    PQW_BYTE_ARRAY,
} pqw_type;

typedef enum {
    PQW_PLAIN,
    PQW_DELTA_BINARY_PACKED,
    PQW_BYTE_STREAM_SPLIT,
    PQW_RLE_DICTIONARY,
} pqw_encoding;

typedef enum {
    PQW_UNCOMPRESSED,
    PQW_SNAPPY,
} pqw_codec;

typedef enum {
    PQW_LOGICAL_NONE,
    PQW_LOGICAL_TIMESTAMP_MILLIS,
    PQW_LOGICAL_TIMESTAMP_MICROS,
    PQW_LOGICAL_DECIMAL,
    PQW_LOGICAL_INTEGER,
    PQW_LOGICAL_STRING,
} pqw_logical_kind;

typedef struct {
    pqw_logical_kind kind;
    uint8_t decimal_scale;
    uint8_t decimal_precision;
    uint8_t integer_bits;
    bool integer_signed;
} pqw_logical;

typedef struct {
    const char *name;
    pqw_type type;
    pqw_encoding encoding;
    pqw_codec codec;
    pqw_logical logical;
    bool optional;
} pqw_column;

typedef struct {
    const uint8_t *data;
    uint32_t length;
} pqw_bytes;

typedef union {
    int32_t i32;
    int64_t i64;
    float f32;
    double f64;
    pqw_bytes bytes;
} pqw_value;

typedef struct {
    void *context;
    pqw_status (*write)(void *context, const uint8_t *data, size_t length);
    pqw_status (*sync)(void *context);
} pqw_sink;

typedef struct {
    void *context;
    pqw_status (*write)(void *context, const uint8_t *data, size_t length);
    pqw_status (*sync)(void *context);
    pqw_status (*rewind)(void *context);
    pqw_status (*read)(void *context, uint8_t *data, size_t capacity, size_t *length);
} pqw_journal;

typedef struct {
    const pqw_column *columns;
    size_t column_count;
    size_t page_capacity;
    uint32_t max_rows_per_group;
    uint32_t row_groups_per_sync;
    const char *created_by;
    pqw_sink data;
    pqw_journal journal;
} pqw_config;

typedef struct {
    uint64_t rows_committed;
    uint32_t rows_buffered;
    uint32_t row_groups;
    uint64_t bytes_written;
} pqw_stats;

typedef struct pqw_writer pqw_writer;

#define PQW_MIN_PAGE_CAPACITY 2048u
#define PQW_MAX_PAGE_CAPACITY (1u << 24)
#define PQW_MIN_RECOVERY_SCRATCH 64u
#define PQW_MAX_ROW_GROUPS_PER_SYNC 256u

size_t pqw_memory_size(const pqw_config *config);
size_t pqw_journal_record_bytes(const pqw_config *config);
size_t pqw_max_value_bytes(const pqw_column *column, size_t page_capacity);
pqw_status pqw_open(pqw_writer **writer, const pqw_config *config, void *memory, size_t memory_size);
pqw_status pqw_write_row(pqw_writer *writer, const pqw_value *row);
pqw_status pqw_write_rows(pqw_writer *writer, const pqw_value *rows, size_t row_count);
pqw_status pqw_write_rows_nullable(pqw_writer *writer, const pqw_value *rows, const uint8_t *present, size_t row_count);
pqw_status pqw_flush_row_group(pqw_writer *writer);
size_t pqw_worst_bytes_after(const pqw_writer *writer, const pqw_value *rows, const uint8_t *present, size_t row_count);
pqw_status pqw_close(pqw_writer *writer);
pqw_stats pqw_get_stats(const pqw_writer *writer);
pqw_status pqw_recover(const pqw_sink *data, const pqw_journal *journal, uint8_t *scratch, size_t scratch_size);
pqw_status pqw_journal_committed_rows(const pqw_journal *journal, uint8_t *scratch, size_t scratch_size, uint64_t *rows);
const char *pqw_status_name(pqw_status status);

#ifdef __cplusplus
}
#endif

#endif
