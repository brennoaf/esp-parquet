#ifndef PQR_H
#define PQR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PQR_OK = 0,
    PQR_ERR_ARGUMENT,
    PQR_ERR_MEMORY,
    PQR_ERR_IO,
    PQR_ERR_FORMAT,
    PQR_ERR_UNSUPPORTED,
} pqr_status;

typedef enum {
    PQR_BOOLEAN = 0,
    PQR_INT32 = 1,
    PQR_INT64 = 2,
    PQR_INT96 = 3,
    PQR_FLOAT = 4,
    PQR_DOUBLE = 5,
    PQR_BYTE_ARRAY = 6,
    PQR_FIXED_LEN_BYTE_ARRAY = 7,
} pqr_type;

typedef enum {
    PQR_REQUIRED = 0,
    PQR_OPTIONAL = 1,
    PQR_REPEATED = 2,
} pqr_repetition;

typedef enum {
    PQR_CODEC_UNCOMPRESSED = 0,
    PQR_CODEC_SNAPPY = 1,
    PQR_CODEC_GZIP = 2,
    PQR_CODEC_LZO = 3,
    PQR_CODEC_BROTLI = 4,
    PQR_CODEC_LZ4 = 5,
    PQR_CODEC_ZSTD = 6,
    PQR_CODEC_LZ4_RAW = 7,
} pqr_codec;

typedef enum {
    PQR_LOGICAL_NONE,
    PQR_LOGICAL_STRING,
    PQR_LOGICAL_MAP,
    PQR_LOGICAL_LIST,
    PQR_LOGICAL_ENUM,
    PQR_LOGICAL_DECIMAL,
    PQR_LOGICAL_DATE,
    PQR_LOGICAL_TIME,
    PQR_LOGICAL_TIMESTAMP,
    PQR_LOGICAL_INTEGER,
    PQR_LOGICAL_UNKNOWN,
    PQR_LOGICAL_JSON,
    PQR_LOGICAL_BSON,
    PQR_LOGICAL_UUID,
    PQR_LOGICAL_FLOAT16,
    PQR_LOGICAL_VARIANT,
    PQR_LOGICAL_GEOMETRY,
    PQR_LOGICAL_GEOGRAPHY,
} pqr_logical_kind;

typedef enum {
    PQR_UNIT_MILLIS,
    PQR_UNIT_MICROS,
    PQR_UNIT_NANOS,
} pqr_time_unit;

typedef struct {
    pqr_logical_kind kind;
    int32_t scale;
    int32_t precision;
    pqr_time_unit unit;
    bool adjusted_to_utc;
    uint8_t bit_width;
    bool is_signed;
} pqr_logical;

typedef struct {
    const char *name;
    bool is_group;
    pqr_type type;
    pqr_repetition repetition;
    int32_t type_length;
    int32_t converted_type;
    pqr_logical logical;
    uint32_t num_children;
    int32_t parent;
} pqr_schema_node;

typedef struct {
    const pqr_schema_node *node;
    pqr_type type;
    int32_t type_length;
    uint16_t max_definition_level;
    uint16_t max_repetition_level;
} pqr_column_info;

typedef struct {
    const uint8_t *data;
    uint32_t length;
} pqr_bytes;

typedef struct {
    uint8_t bytes[12];
} pqr_int96;

typedef struct {
    pqr_codec codec;
    int64_t num_values;
    int64_t total_compressed_size;
    int64_t total_uncompressed_size;
    int64_t data_page_offset;
    int64_t dictionary_page_offset;
    bool has_null_count;
    int64_t null_count;
    pqr_bytes min;
    pqr_bytes max;
    uint32_t encodings;
} pqr_chunk_info;

typedef struct {
    int64_t num_rows;
    int64_t total_byte_size;
} pqr_row_group_info;

typedef struct {
    void *context;
    pqr_status (*read)(void *context, uint64_t offset, uint8_t *data, size_t length);
    const uint8_t *(*map)(void *context, uint64_t offset, size_t length);
    uint64_t size;
} pqr_source;

typedef struct pqr_reader pqr_reader;
typedef struct pqr_column pqr_column;

typedef struct {
    size_t levels;
    size_t values;
} pqr_batch;

#define PQR_MAX_STATISTICS_BYTES 256u

pqr_status pqr_memory_required(const pqr_source *source, size_t *bytes);
pqr_status pqr_open(pqr_reader **reader, const pqr_source *source, void *memory, size_t memory_size);

int64_t pqr_num_rows(const pqr_reader *reader);
const char *pqr_created_by(const pqr_reader *reader);
size_t pqr_schema_count(const pqr_reader *reader);
const pqr_schema_node *pqr_schema_node_at(const pqr_reader *reader, size_t index);
size_t pqr_column_count(const pqr_reader *reader);
const pqr_column_info *pqr_column_at(const pqr_reader *reader, size_t index);
size_t pqr_column_path(const pqr_reader *reader, size_t index, char *buffer, size_t capacity);
size_t pqr_row_group_count(const pqr_reader *reader);
const pqr_row_group_info *pqr_row_group_at(const pqr_reader *reader, size_t index);
const pqr_chunk_info *pqr_chunk_at(const pqr_reader *reader, size_t row_group, size_t column);

pqr_status pqr_column_memory_required(const pqr_reader *reader, size_t row_group, size_t column, size_t *bytes);
pqr_status pqr_column_open(const pqr_reader *reader, size_t row_group, size_t column, void *memory,
                           size_t memory_size, pqr_column **out);
pqr_status pqr_column_read(pqr_column *column, size_t max_levels, uint16_t *definition_levels,
                           uint16_t *repetition_levels, void *values, pqr_batch *batch);
size_t pqr_value_size(pqr_type type);

pqr_source pqr_memory_source(const uint8_t *data, size_t size);
const char *pqr_status_name(pqr_status status);

#ifdef __cplusplus
}
#endif

#endif
