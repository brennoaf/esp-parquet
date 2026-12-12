#include "pqw.h"

#include <string.h>

#include "pqw_column.h"
#include "pqw_footer.h"
#include "pqw_snappy.h"
#include "pqw_thrift.h"

#define ALIGNMENT 8u
#define PAGE_HEADER_CAPACITY 64u
#define ROW_GROUP_BYTES_PER_COLUMN 128u
#define ROW_GROUP_BYTES_FIXED 64u
#define MAX_COLUMN_NAME 255u
#define ROW_GROUP_BYTES_PER_BYTE_ARRAY (2u * PQW_BOUND_MAX_BYTES + 32u)
#define PAGE_WORST_OVERHEAD (2u * PAGE_HEADER_CAPACITY)

enum {
    PARQUET_TYPE_INT32 = 1,
    PARQUET_TYPE_INT64 = 2,
    PARQUET_TYPE_FLOAT = 4,
    PARQUET_TYPE_DOUBLE = 5,
    PARQUET_TYPE_BYTE_ARRAY = 6,
};

enum {
    PARQUET_REQUIRED = 0,
    PARQUET_OPTIONAL = 1,
    PARQUET_PAGE_DATA = 0,
    PARQUET_PAGE_DICTIONARY = 2,
    PARQUET_ENCODING_PLAIN = 0,
    PARQUET_ENCODING_RLE = 3,
    PARQUET_ENCODING_DELTA_BINARY_PACKED = 5,
    PARQUET_ENCODING_RLE_DICTIONARY = 8,
    PARQUET_ENCODING_BYTE_STREAM_SPLIT = 9,
};

enum {
    CONVERTED_UTF8 = 0,
    CONVERTED_DECIMAL = 5,
    CONVERTED_TIMESTAMP_MILLIS = 9,
    CONVERTED_TIMESTAMP_MICROS = 10,
    CONVERTED_UINT_8 = 11,
    CONVERTED_UINT_16 = 12,
    CONVERTED_INT_8 = 15,
    CONVERTED_INT_16 = 16,
    CONVERTED_INT_32 = 17,
    CONVERTED_INT_64 = 18,
};

typedef struct {
    uint64_t start;
    uint64_t offset;
    uint64_t dictionary_offset;
    uint64_t uncompressed;
    uint64_t compressed;
    uint32_t values;
    uint32_t nulls;
    pqw_encoding encoding;
    bool has_dictionary;
} chunk_info;

struct pqw_writer {
    pqw_config config;
    pqw_column_state *columns;
    chunk_info *chunks;
    uint8_t *scratch;
    uint16_t *hash_table;
    uint8_t *schema;
    size_t schema_length;
    uint8_t *pending;
    size_t record_capacity;
    size_t pending_length;
    uint32_t pending_groups;
    uint32_t pending_rows;
    uint64_t offset;
    uint64_t rows_committed;
    uint32_t rows_buffered;
    uint32_t row_groups;
    uint32_t max_rows;
    bool open;
    bool has_required;
    bool has_byte_arrays;
};

typedef struct {
    size_t columns;
    size_t chunks;
    size_t pages;
    size_t blocks;
    size_t scratch;
    size_t table;
    size_t schema;
    size_t pending;
    size_t record_capacity;
    size_t total;
    bool snappy;
    bool has_required;
    bool has_byte_arrays;
} layout;

static size_t align_up(size_t value)
{
    return (value + ALIGNMENT - 1) & ~(size_t)(ALIGNMENT - 1);
}

static int32_t parquet_type(pqw_type type)
{
    switch (type) {
    case PQW_INT32: return PARQUET_TYPE_INT32;
    case PQW_INT64: return PARQUET_TYPE_INT64;
    case PQW_FLOAT: return PARQUET_TYPE_FLOAT;
    case PQW_DOUBLE: return PARQUET_TYPE_DOUBLE;
    case PQW_BYTE_ARRAY: return PARQUET_TYPE_BYTE_ARRAY;
    }
    return -1;
}

static int32_t parquet_encoding(pqw_encoding encoding)
{
    switch (encoding) {
    case PQW_PLAIN: return PARQUET_ENCODING_PLAIN;
    case PQW_DELTA_BINARY_PACKED: return PARQUET_ENCODING_DELTA_BINARY_PACKED;
    case PQW_BYTE_STREAM_SPLIT: return PARQUET_ENCODING_BYTE_STREAM_SPLIT;
    case PQW_RLE_DICTIONARY: return PARQUET_ENCODING_RLE_DICTIONARY;
    }
    return -1;
}

static bool logical_valid(const pqw_column *column)
{
    const pqw_logical *logical = &column->logical;
    switch (logical->kind) {
    case PQW_LOGICAL_NONE:
        return true;
    case PQW_LOGICAL_TIMESTAMP_MILLIS:
    case PQW_LOGICAL_TIMESTAMP_MICROS:
        return column->type == PQW_INT64;
    case PQW_LOGICAL_DECIMAL: {
        uint8_t max_precision = column->type == PQW_INT32 ? 9 : column->type == PQW_INT64 ? 18 : 0;
        return logical->decimal_precision >= 1 && logical->decimal_precision <= max_precision
            && logical->decimal_scale <= logical->decimal_precision;
    }
    case PQW_LOGICAL_INTEGER:
        if (column->type == PQW_INT32) {
            return logical->integer_bits == 8 || logical->integer_bits == 16
                || (logical->integer_bits == 32 && logical->integer_signed);
        }
        return column->type == PQW_INT64 && logical->integer_bits == 64 && logical->integer_signed;
    case PQW_LOGICAL_STRING:
        return column->type == PQW_BYTE_ARRAY;
    }
    return false;
}

static bool column_valid(const pqw_column *column)
{
    if (!column->name || column->name[0] == '\0' || strlen(column->name) > MAX_COLUMN_NAME) {
        return false;
    }
    if (parquet_type(column->type) < 0 || parquet_encoding(column->encoding) < 0) {
        return false;
    }
    if (column->codec != PQW_UNCOMPRESSED && column->codec != PQW_SNAPPY) {
        return false;
    }
    bool integer = column->type == PQW_INT32 || column->type == PQW_INT64;
    if (column->encoding == PQW_DELTA_BINARY_PACKED && !integer) {
        return false;
    }
    bool floating = column->type == PQW_FLOAT || column->type == PQW_DOUBLE;
    if (column->encoding == PQW_BYTE_STREAM_SPLIT && !floating) {
        return false;
    }
    if (column->encoding == PQW_RLE_DICTIONARY && column->type != PQW_BYTE_ARRAY) {
        return false;
    }
    return logical_valid(column);
}

static bool config_valid(const pqw_config *config)
{
    if (!config || !config->columns || config->column_count == 0 || config->column_count > INT32_MAX - 1) {
        return false;
    }
    if (config->page_capacity < PQW_MIN_PAGE_CAPACITY || config->page_capacity > PQW_MAX_PAGE_CAPACITY) {
        return false;
    }
    if (config->row_groups_per_sync == 0 || config->row_groups_per_sync > PQW_MAX_ROW_GROUPS_PER_SYNC) {
        return false;
    }
    if (!config->created_by || strlen(config->created_by) > PQW_MAX_CREATED_BY) {
        return false;
    }
    if (!config->data.write || !config->data.sync) {
        return false;
    }
    const pqw_journal *journal = &config->journal;
    if (!journal->write || !journal->sync || !journal->rewind || !journal->read) {
        return false;
    }
    for (size_t i = 0; i < config->column_count; i++) {
        if (!column_valid(&config->columns[i])) {
            return false;
        }
    }
    return true;
}

static int32_t converted_type(const pqw_column *column)
{
    const pqw_logical *logical = &column->logical;
    switch (logical->kind) {
    case PQW_LOGICAL_TIMESTAMP_MILLIS: return CONVERTED_TIMESTAMP_MILLIS;
    case PQW_LOGICAL_TIMESTAMP_MICROS: return CONVERTED_TIMESTAMP_MICROS;
    case PQW_LOGICAL_DECIMAL: return CONVERTED_DECIMAL;
    case PQW_LOGICAL_STRING: return CONVERTED_UTF8;
    case PQW_LOGICAL_INTEGER:
        switch (logical->integer_bits) {
        case 8: return logical->integer_signed ? CONVERTED_INT_8 : CONVERTED_UINT_8;
        case 16: return logical->integer_signed ? CONVERTED_INT_16 : CONVERTED_UINT_16;
        case 32: return CONVERTED_INT_32;
        default: return CONVERTED_INT_64;
        }
    case PQW_LOGICAL_NONE:
        break;
    }
    return -1;
}

static void serialize_logical(pqw_thrift *thrift, const pqw_logical *logical)
{
    switch (logical->kind) {
    case PQW_LOGICAL_TIMESTAMP_MILLIS:
    case PQW_LOGICAL_TIMESTAMP_MICROS:
        pqw_thrift_field_struct_begin(thrift, 10);
        pqw_thrift_field_struct_begin(thrift, 8);
        pqw_thrift_field_bool(thrift, 1, true);
        pqw_thrift_field_struct_begin(thrift, 2);
        pqw_thrift_field_struct_begin(thrift, logical->kind == PQW_LOGICAL_TIMESTAMP_MILLIS ? 1 : 2);
        pqw_thrift_struct_end(thrift);
        pqw_thrift_struct_end(thrift);
        pqw_thrift_struct_end(thrift);
        pqw_thrift_struct_end(thrift);
        break;
    case PQW_LOGICAL_STRING:
        pqw_thrift_field_struct_begin(thrift, 10);
        pqw_thrift_field_struct_begin(thrift, 1);
        pqw_thrift_struct_end(thrift);
        pqw_thrift_struct_end(thrift);
        break;
    case PQW_LOGICAL_DECIMAL:
        pqw_thrift_field_struct_begin(thrift, 10);
        pqw_thrift_field_struct_begin(thrift, 5);
        pqw_thrift_field_i32(thrift, 1, logical->decimal_scale);
        pqw_thrift_field_i32(thrift, 2, logical->decimal_precision);
        pqw_thrift_struct_end(thrift);
        pqw_thrift_struct_end(thrift);
        break;
    case PQW_LOGICAL_INTEGER:
        pqw_thrift_field_struct_begin(thrift, 10);
        pqw_thrift_field_struct_begin(thrift, 10);
        pqw_thrift_field_byte(thrift, 1, (int8_t)logical->integer_bits);
        pqw_thrift_field_bool(thrift, 2, logical->integer_signed);
        pqw_thrift_struct_end(thrift);
        pqw_thrift_struct_end(thrift);
        break;
    case PQW_LOGICAL_NONE:
        break;
    }
}

static void serialize_schema(pqw_thrift *thrift, const pqw_config *config)
{
    pqw_thrift_struct_begin(thrift);
    pqw_thrift_field_string(thrift, 4, "schema");
    pqw_thrift_field_i32(thrift, 5, (int32_t)config->column_count);
    pqw_thrift_struct_end(thrift);

    for (size_t i = 0; i < config->column_count; i++) {
        const pqw_column *column = &config->columns[i];
        int32_t converted = converted_type(column);
        pqw_thrift_struct_begin(thrift);
        pqw_thrift_field_i32(thrift, 1, parquet_type(column->type));
        pqw_thrift_field_i32(thrift, 3, column->optional ? PARQUET_OPTIONAL : PARQUET_REQUIRED);
        pqw_thrift_field_string(thrift, 4, column->name);
        if (converted >= 0) {
            pqw_thrift_field_i32(thrift, 6, converted);
        }
        if (column->logical.kind == PQW_LOGICAL_DECIMAL) {
            pqw_thrift_field_i32(thrift, 7, column->logical.decimal_scale);
            pqw_thrift_field_i32(thrift, 8, column->logical.decimal_precision);
        }
        serialize_logical(thrift, &column->logical);
        pqw_thrift_struct_end(thrift);
    }
}

static size_t schema_length(const pqw_config *config)
{
    pqw_thrift counter;
    pqw_thrift_init(&counter, NULL, 0);
    serialize_schema(&counter, config);
    return counter.invalid ? 0 : counter.length;
}

static bool compute_layout(const pqw_config *config, layout *out)
{
    if (!config_valid(config)) {
        return false;
    }
    size_t count = config->column_count;
    size_t names = 0;
    size_t blocks = 0;
    size_t pages = 0;
    size_t largest_compressed_input = config->page_capacity;
    bool snappy = false;
    bool has_required = false;
    size_t byte_array_columns = 0;
    for (size_t i = 0; i < count; i++) {
        const pqw_column *column = &config->columns[i];
        names += strlen(column->name);
        blocks += pqw_column_block_bytes(column);
        pages += align_up(pqw_column_page_bytes(column, config->page_capacity));
        size_t input = pqw_column_level_bytes(column, config->page_capacity) + config->page_capacity;
        if (input > largest_compressed_input) largest_compressed_input = input;
        snappy = snappy || column->codec == PQW_SNAPPY;
        has_required = has_required || !column->optional;
        byte_array_columns += column->type == PQW_BYTE_ARRAY ? 1u : 0u;
    }
    size_t schema = schema_length(config);
    if (schema == 0) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->snappy = snappy;
    out->has_required = has_required;
    out->has_byte_arrays = byte_array_columns > 0;
    out->columns = align_up(sizeof(struct pqw_writer));
    out->chunks = out->columns + align_up(count * sizeof(pqw_column_state));
    out->pages = out->chunks + align_up(count * sizeof(chunk_info));
    out->blocks = out->pages + pages;
    out->scratch = out->blocks + align_up(blocks);
    size_t scratch_size = snappy ? pqw_snappy_max_compressed_length(largest_compressed_input) : 0;
    size_t table_size = snappy ? PQW_SNAPPY_TABLE_ENTRIES * sizeof(uint16_t) : 0;
    out->table = out->scratch + align_up(scratch_size);
    out->schema = out->table + align_up(table_size);
    out->pending = out->schema + align_up(schema);
    out->record_capacity = PQW_RECORD_HEADER_SIZE + ROW_GROUP_BYTES_FIXED + count * ROW_GROUP_BYTES_PER_COLUMN
        + byte_array_columns * ROW_GROUP_BYTES_PER_BYTE_ARRAY + names + PQW_RECORD_TRAILER_SIZE;
    out->total = out->pending + align_up(out->record_capacity * config->row_groups_per_sync);
    return true;
}

static pqw_status data_write(pqw_writer *writer, const uint8_t *data, size_t length)
{
    pqw_status status = writer->config.data.write(writer->config.data.context, data, length);
    if (status == PQW_OK) {
        writer->offset += length;
    }
    return status;
}

size_t pqw_memory_size(const pqw_config *config)
{
    layout plan;
    return compute_layout(config, &plan) ? plan.total : 0;
}

size_t pqw_journal_record_bytes(const pqw_config *config)
{
    layout plan;
    return compute_layout(config, &plan) ? plan.record_capacity : 0;
}

size_t pqw_max_value_bytes(const pqw_column *column, size_t page_capacity)
{
    return column ? pqw_column_max_value_bytes(column, page_capacity) : 0;
}

pqw_status pqw_open(pqw_writer **writer, const pqw_config *config, void *memory, size_t memory_size)
{
    layout plan;
    if (!writer || !memory || ((uintptr_t)memory % ALIGNMENT) != 0 || !compute_layout(config, &plan)) {
        return PQW_ERR_ARGUMENT;
    }
    if (memory_size < plan.total) {
        return PQW_ERR_MEMORY;
    }
    uint8_t *base = memory;
    struct pqw_writer *w = (struct pqw_writer *)base;
    memset(w, 0, sizeof(*w));
    w->config = *config;
    w->columns = (pqw_column_state *)(base + plan.columns);
    w->chunks = (chunk_info *)(base + plan.chunks);
    w->scratch = plan.snappy ? base + plan.scratch : NULL;
    w->hash_table = plan.snappy ? (uint16_t *)(void *)(base + plan.table) : NULL;
    w->schema = base + plan.schema;
    w->pending = base + plan.pending;
    w->record_capacity = plan.record_capacity;
    w->max_rows = config->max_rows_per_group == 0 ? INT32_MAX : config->max_rows_per_group;
    w->has_required = plan.has_required;
    w->has_byte_arrays = plan.has_byte_arrays;

    uint8_t *block = base + plan.blocks;
    uint8_t *storage = base + plan.pages;
    for (size_t i = 0; i < config->column_count; i++) {
        pqw_column_init(&w->columns[i], &config->columns[i], storage, config->page_capacity, block);
        storage += align_up(pqw_column_page_bytes(&config->columns[i], config->page_capacity));
        block += pqw_column_block_bytes(&config->columns[i]);
    }

    pqw_thrift thrift;
    pqw_thrift_init(&thrift, w->schema, plan.pending - plan.schema);
    serialize_schema(&thrift, config);
    if (!pqw_thrift_ok(&thrift)) {
        return PQW_ERR_MEMORY;
    }
    w->schema_length = thrift.length;

    pqw_status status = data_write(w, (const uint8_t *)"PAR1", 4);
    if (status != PQW_OK) {
        return status;
    }
    uint8_t created_by[PQW_MAX_CREATED_BY + 1];
    size_t created_by_length = strlen(config->created_by);
    created_by[0] = (uint8_t)created_by_length;
    memcpy(created_by + 1, config->created_by, created_by_length);
    status = pqw_journal_append(&config->journal, PQW_RECORD_SCHEMA, (uint32_t)config->column_count,
                                created_by, created_by_length + 1, w->schema, w->schema_length);
    if (status != PQW_OK) {
        return status;
    }
    w->open = true;
    *writer = w;
    return PQW_OK;
}

static pqw_status write_page_bytes(pqw_writer *writer, chunk_info *chunk, const pqw_column_state *column,
                                   const pqw_page *page, bool dictionary)
{
    const uint8_t *body = page->data;
    size_t body_length = page->length;
    if (column->codec == PQW_SNAPPY) {
        body_length = pqw_snappy_compress(page->data, page->length, writer->scratch, writer->hash_table);
        body = writer->scratch;
    }
    uint8_t header[PAGE_HEADER_CAPACITY];
    pqw_thrift thrift;
    pqw_thrift_init(&thrift, header, sizeof(header));
    pqw_thrift_struct_begin(&thrift);
    pqw_thrift_field_i32(&thrift, 1, dictionary ? PARQUET_PAGE_DICTIONARY : PARQUET_PAGE_DATA);
    pqw_thrift_field_i32(&thrift, 2, (int32_t)page->length);
    pqw_thrift_field_i32(&thrift, 3, (int32_t)body_length);
    if (dictionary) {
        pqw_thrift_field_struct_begin(&thrift, 7);
        pqw_thrift_field_i32(&thrift, 1, (int32_t)page->count);
        pqw_thrift_field_i32(&thrift, 2, PARQUET_ENCODING_PLAIN);
        pqw_thrift_struct_end(&thrift);
    } else {
        pqw_thrift_field_struct_begin(&thrift, 5);
        pqw_thrift_field_i32(&thrift, 1, (int32_t)page->count);
        pqw_thrift_field_i32(&thrift, 2, parquet_encoding(chunk->encoding));
        pqw_thrift_field_i32(&thrift, 3, PARQUET_ENCODING_RLE);
        pqw_thrift_field_i32(&thrift, 4, PARQUET_ENCODING_RLE);
        pqw_thrift_struct_end(&thrift);
    }
    pqw_thrift_struct_end(&thrift);
    if (!pqw_thrift_ok(&thrift)) {
        return PQW_ERR_MEMORY;
    }
    chunk->uncompressed += thrift.length + page->length;
    chunk->compressed += thrift.length + body_length;
    pqw_status status = data_write(writer, header, thrift.length);
    if (status == PQW_OK) {
        status = data_write(writer, body, body_length);
    }
    return status;
}

static pqw_status write_page(pqw_writer *writer, size_t index)
{
    pqw_column_state *column = &writer->columns[index];
    chunk_info *chunk = &writer->chunks[index];
    memset(chunk, 0, sizeof(*chunk));
    chunk->start = writer->offset;
    chunk->encoding = pqw_column_page_encoding(column);
    chunk->nulls = column->null_count;
    pqw_page dictionary = pqw_column_dictionary_page(column);
    if (dictionary.data) {
        chunk->has_dictionary = true;
        chunk->dictionary_offset = writer->offset;
        pqw_status status = write_page_bytes(writer, chunk, column, &dictionary, true);
        if (status != PQW_OK) {
            return status;
        }
    }
    pqw_page page = pqw_column_finish(column);
    chunk->offset = writer->offset;
    chunk->values = page.count;
    return write_page_bytes(writer, chunk, column, &page, false);
}

static size_t serialize_row_group(pqw_writer *writer, uint64_t group_offset, uint8_t *out, size_t capacity)
{
    const pqw_config *config = &writer->config;
    uint64_t uncompressed = 0;
    uint64_t compressed = 0;
    pqw_thrift thrift;
    pqw_thrift_init(&thrift, out, capacity);
    pqw_thrift_struct_begin(&thrift);
    pqw_thrift_field_list_begin(&thrift, 1, PQW_TC_STRUCT, (uint32_t)config->column_count);
    for (size_t i = 0; i < config->column_count; i++) {
        const pqw_column *spec = &config->columns[i];
        const pqw_column_state *column = &writer->columns[i];
        const chunk_info *chunk = &writer->chunks[i];
        uncompressed += chunk->uncompressed;
        compressed += chunk->compressed;

        pqw_thrift_struct_begin(&thrift);
        pqw_thrift_field_i64(&thrift, 2, (int64_t)chunk->start);
        pqw_thrift_field_struct_begin(&thrift, 3);
        pqw_thrift_field_i32(&thrift, 1, parquet_type(spec->type));
        pqw_thrift_field_list_begin(&thrift, 2, PQW_TC_I32, 1u + (spec->optional ? 1u : 0u) + (chunk->has_dictionary ? 1u : 0u));
        pqw_thrift_element_i32(&thrift, parquet_encoding(chunk->encoding));
        if (chunk->has_dictionary) {
            pqw_thrift_element_i32(&thrift, PARQUET_ENCODING_PLAIN);
        }
        if (spec->optional) {
            pqw_thrift_element_i32(&thrift, PARQUET_ENCODING_RLE);
        }
        pqw_thrift_field_list_begin(&thrift, 3, PQW_TC_BINARY, 1);
        pqw_thrift_element_string(&thrift, spec->name);
        pqw_thrift_field_i32(&thrift, 4, spec->codec == PQW_SNAPPY ? 1 : 0);
        pqw_thrift_field_i64(&thrift, 5, chunk->values);
        pqw_thrift_field_i64(&thrift, 6, (int64_t)chunk->uncompressed);
        pqw_thrift_field_i64(&thrift, 7, (int64_t)chunk->compressed);
        pqw_thrift_field_i64(&thrift, 9, (int64_t)chunk->offset);
        if (chunk->has_dictionary) {
            pqw_thrift_field_i64(&thrift, 11, (int64_t)chunk->dictionary_offset);
        }
        pqw_thrift_field_struct_begin(&thrift, 12);
        pqw_thrift_field_i64(&thrift, 3, chunk->nulls);
        uint8_t min[PQW_BOUND_MAX_BYTES];
        uint8_t max[PQW_BOUND_MAX_BYTES];
        size_t max_length = 0;
        size_t min_length = 0;
        if (pqw_column_bound(column, true, max, &max_length) && pqw_column_bound(column, false, min, &min_length)) {
            pqw_thrift_field_binary(&thrift, 5, max, max_length);
            pqw_thrift_field_binary(&thrift, 6, min, min_length);
        }
        pqw_thrift_struct_end(&thrift);
        pqw_thrift_struct_end(&thrift);
        pqw_thrift_struct_end(&thrift);
    }
    pqw_thrift_field_i64(&thrift, 2, (int64_t)uncompressed);
    pqw_thrift_field_i64(&thrift, 3, writer->rows_buffered);
    pqw_thrift_field_i64(&thrift, 5, (int64_t)group_offset);
    pqw_thrift_field_i64(&thrift, 6, (int64_t)compressed);
    pqw_thrift_struct_end(&thrift);
    return pqw_thrift_ok(&thrift) ? thrift.length : 0;
}

static pqw_status commit_pending(pqw_writer *writer)
{
    if (writer->pending_groups == 0) {
        return PQW_OK;
    }
    const pqw_config *config = &writer->config;
    pqw_status status = config->data.sync(config->data.context);
    if (status == PQW_OK) {
        status = config->journal.write(config->journal.context, writer->pending, writer->pending_length);
    }
    if (status == PQW_OK) {
        status = config->journal.sync(config->journal.context);
    }
    if (status != PQW_OK) {
        writer->open = false;
        return status;
    }
    writer->rows_committed += writer->pending_rows;
    writer->row_groups += writer->pending_groups;
    writer->pending_length = 0;
    writer->pending_groups = 0;
    writer->pending_rows = 0;
    return PQW_OK;
}

static pqw_status close_row_group(pqw_writer *writer)
{
    const pqw_config *config = &writer->config;
    uint64_t group_offset = writer->offset;
    for (size_t i = 0; i < config->column_count; i++) {
        pqw_status status = write_page(writer, i);
        if (status != PQW_OK) {
            return status;
        }
    }
    uint8_t *record = writer->pending + writer->pending_length;
    size_t payload_capacity = writer->record_capacity - PQW_RECORD_HEADER_SIZE - PQW_RECORD_TRAILER_SIZE;
    size_t length = serialize_row_group(writer, group_offset, record + PQW_RECORD_HEADER_SIZE, payload_capacity);
    if (length == 0) {
        return PQW_ERR_MEMORY;
    }
    writer->pending_length += pqw_journal_seal(record, PQW_RECORD_ROW_GROUP, writer->rows_buffered, length);
    writer->pending_groups++;
    writer->pending_rows += writer->rows_buffered;
    for (size_t i = 0; i < config->column_count; i++) {
        pqw_column_reset(&writer->columns[i]);
    }
    writer->rows_buffered = 0;
    return PQW_OK;
}

pqw_status pqw_flush_row_group(pqw_writer *writer)
{
    if (!writer || !writer->open) {
        return PQW_ERR_STATE;
    }
    if (writer->rows_buffered == 0) {
        return PQW_OK;
    }
    pqw_status status = close_row_group(writer);
    if (status != PQW_OK) {
        writer->open = false;
        return status;
    }
    if (writer->pending_groups >= writer->config.row_groups_per_sync) {
        return commit_pending(writer);
    }
    return PQW_OK;
}

static uint32_t group_room(const pqw_writer *writer)
{
    uint32_t room = writer->max_rows - writer->rows_buffered;
    for (size_t i = 0; i < writer->config.column_count && room > 0; i++) {
        uint32_t column_room = pqw_column_room(&writer->columns[i]);
        if (column_room < room) room = column_room;
    }
    return room;
}

static bool required_columns_present(const pqw_writer *writer, const uint8_t *present, size_t row_count)
{
    size_t columns = writer->config.column_count;
    for (size_t c = 0; c < columns; c++) {
        if (writer->config.columns[c].optional) {
            continue;
        }
        for (size_t row = 0; row < row_count; row++) {
            if (!present[row * columns + c]) {
                return false;
            }
        }
    }
    return true;
}

static bool byte_arrays_valid(const pqw_writer *writer, const pqw_value *rows, const uint8_t *present, size_t row_count)
{
    size_t columns = writer->config.column_count;
    for (size_t c = 0; c < columns; c++) {
        const pqw_column *spec = &writer->config.columns[c];
        if (spec->type != PQW_BYTE_ARRAY) {
            continue;
        }
        size_t limit = pqw_column_max_value_bytes(spec, writer->config.page_capacity);
        for (size_t row = 0; row < row_count; row++) {
            size_t position = row * columns + c;
            if (present && !present[position]) {
                continue;
            }
            const pqw_bytes *value = &rows[position].bytes;
            if (value->length > limit || (value->length > 0 && !value->data)) {
                return false;
            }
        }
    }
    return true;
}

static uint32_t next_batch(pqw_writer *writer, const pqw_value *rows, const uint8_t *present, size_t row_count)
{
    uint32_t room = group_room(writer);
    uint32_t batch = row_count < room ? (uint32_t)row_count : room;
    if (!writer->has_byte_arrays) {
        return batch;
    }
    size_t columns = writer->config.column_count;
    for (size_t i = 0; i < columns && batch > 0; i++) {
        pqw_column_state *column = &writer->columns[i];
        if (column->type == PQW_BYTE_ARRAY) {
            batch = pqw_column_reserve(column, rows + i, present ? present + i : NULL, columns, batch);
        }
    }
    return batch;
}

static pqw_status write_rows(pqw_writer *writer, const pqw_value *rows, const uint8_t *present, size_t row_count)
{
    size_t columns = writer->config.column_count;
    if (writer->has_byte_arrays && !byte_arrays_valid(writer, rows, present, row_count)) {
        return PQW_ERR_ARGUMENT;
    }
    while (row_count > 0) {
        uint32_t batch = next_batch(writer, rows, present, row_count);
        if (batch == 0) {
            pqw_status status = pqw_flush_row_group(writer);
            if (status != PQW_OK) {
                return status;
            }
            batch = next_batch(writer, rows, present, row_count);
            if (batch == 0) {
                writer->open = false;
                return PQW_ERR_MEMORY;
            }
        }
        for (size_t i = 0; i < columns; i++) {
            pqw_column_append(&writer->columns[i], rows + i, present ? present + i : NULL, columns, batch);
        }
        writer->rows_buffered += batch;
        rows += (size_t)batch * columns;
        if (present) {
            present += (size_t)batch * columns;
        }
        row_count -= batch;
    }
    return PQW_OK;
}

pqw_status pqw_write_rows(pqw_writer *writer, const pqw_value *rows, size_t row_count)
{
    if (!writer || !writer->open) {
        return PQW_ERR_STATE;
    }
    if (!rows && row_count > 0) {
        return PQW_ERR_ARGUMENT;
    }
    return write_rows(writer, rows, NULL, row_count);
}

pqw_status pqw_write_rows_nullable(pqw_writer *writer, const pqw_value *rows, const uint8_t *present, size_t row_count)
{
    if (!writer || !writer->open) {
        return PQW_ERR_STATE;
    }
    if ((!rows || !present) && row_count > 0) {
        return PQW_ERR_ARGUMENT;
    }
    if (writer->has_required && !required_columns_present(writer, present, row_count)) {
        return PQW_ERR_ARGUMENT;
    }
    return write_rows(writer, rows, present, row_count);
}

pqw_status pqw_write_row(pqw_writer *writer, const pqw_value *row)
{
    return pqw_write_rows(writer, row, 1);
}

pqw_status pqw_close(pqw_writer *writer)
{
    pqw_status status = pqw_flush_row_group(writer);
    if (status == PQW_OK) {
        status = commit_pending(writer);
    }
    if (status != PQW_OK) {
        return status;
    }
    writer->open = false;
    pqw_column_state *first = &writer->columns[0];
    return pqw_footer_write(&writer->config.data, &writer->config.journal, first->page, first->capacity);
}

size_t pqw_worst_bytes_after(const pqw_writer *writer, const pqw_value *rows, const uint8_t *present, size_t row_count)
{
    if (!writer) {
        return 0;
    }
    size_t columns = writer->config.column_count;
    size_t bytes = 0;
    for (size_t i = 0; i < columns; i++) {
        bytes += pqw_column_worst_bytes(&writer->columns[i], rows ? rows + i : NULL, present ? present + i : NULL, columns,
                                        (uint32_t)row_count) + PAGE_WORST_OVERHEAD;
    }
    return bytes;
}

pqw_stats pqw_get_stats(const pqw_writer *writer)
{
    pqw_stats stats = { 0 };
    if (writer) {
        stats.rows_committed = writer->rows_committed;
        stats.rows_buffered = writer->rows_buffered + writer->pending_rows;
        stats.row_groups = writer->row_groups;
        stats.bytes_written = writer->offset;
    }
    return stats;
}

pqw_status pqw_recover(const pqw_sink *data, const pqw_journal *journal, uint8_t *scratch, size_t scratch_size)
{
    if (!data || !data->write || !data->sync || !journal || !journal->rewind || !journal->read) {
        return PQW_ERR_ARGUMENT;
    }
    return pqw_footer_write(data, journal, scratch, scratch_size);
}

const char *pqw_status_name(pqw_status status)
{
    switch (status) {
    case PQW_OK: return "ok";
    case PQW_ERR_ARGUMENT: return "invalid argument";
    case PQW_ERR_MEMORY: return "insufficient memory";
    case PQW_ERR_IO: return "io error";
    case PQW_ERR_STATE: return "invalid state";
    case PQW_ERR_CORRUPT: return "corrupt journal";
    }
    return "unknown";
}
