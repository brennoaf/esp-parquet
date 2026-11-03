#include <string.h>

#include "pqr_internal.h"
#include "pqr_reader.h"

#define FOOTER_WINDOW 512u
#define MIN_FILE_SIZE 12u

typedef struct {
    uint8_t *base;
    size_t capacity;
    size_t used;
    bool measure;
    bool exhausted;
} arena;

typedef struct {
    uint32_t index;
    uint32_t remaining;
    uint16_t definition;
    uint16_t repetition;
} schema_frame;

typedef struct {
    pqr_tin tin;
    arena memory;
    struct pqr_reader *reader;
    uint32_t leaf_count;
    schema_frame *frames;
    pqr_column_info *columns;
    pqr_status status;
} parse_context;

static void *arena_alloc(arena *memory, size_t size)
{
    size = (size + 7u) & ~(size_t)7u;
    if (memory->measure) {
        memory->used += size;
        return NULL;
    }
    if (size > memory->capacity - memory->used) {
        memory->exhausted = true;
        return NULL;
    }
    void *block = memory->base + memory->used;
    memory->used += size;
    memset(block, 0, size);
    return block;
}

static bool context_ok(const parse_context *context)
{
    return context->status == PQR_OK && context->tin.status == PQR_OK && !context->memory.exhausted;
}

static pqr_status context_status(const parse_context *context)
{
    if (context->memory.exhausted) return PQR_ERR_MEMORY;
    if (context->tin.status != PQR_OK) return context->tin.status;
    return context->status;
}

static const char *read_string(parse_context *context)
{
    uint32_t length = pqr_tin_binary_length(&context->tin);
    char *text = arena_alloc(&context->memory, (size_t)length + 1);
    pqr_tin_copy(&context->tin, (uint8_t *)text, length);
    return text;
}

static pqr_bytes read_statistic(parse_context *context)
{
    uint32_t length = pqr_tin_binary_length(&context->tin);
    if (length > PQR_MAX_STATISTICS_BYTES) {
        pqr_tin_skip_bytes(&context->tin, length);
        return (pqr_bytes){ 0 };
    }
    uint8_t *data = arena_alloc(&context->memory, length == 0 ? 1 : length);
    pqr_tin_copy(&context->tin, data, length);
    return (pqr_bytes){ data, length };
}

static void parse_time_unit(parse_context *context, pqr_logical *logical)
{
    int16_t last = 0;
    uint8_t type;
    int16_t id;
    while (pqr_tin_field(&context->tin, &last, &type, &id)) {
        if (id >= 1 && id <= 3) {
            logical->unit = (pqr_time_unit)(id - 1);
        }
        pqr_tin_skip(&context->tin, type, 0);
    }
}

static void parse_logical_details(parse_context *context, pqr_logical *logical)
{
    int16_t last = 0;
    uint8_t type;
    int16_t id;
    while (pqr_tin_field(&context->tin, &last, &type, &id)) {
        switch (logical->kind) {
        case PQR_LOGICAL_DECIMAL:
            if (id == 1 && type == PQR_TC_I32) { logical->scale = pqr_tin_i32(&context->tin); continue; }
            if (id == 2 && type == PQR_TC_I32) { logical->precision = pqr_tin_i32(&context->tin); continue; }
            break;
        case PQR_LOGICAL_TIME:
        case PQR_LOGICAL_TIMESTAMP:
            if (id == 1 && (type == PQR_TC_TRUE || type == PQR_TC_FALSE)) {
                logical->adjusted_to_utc = type == PQR_TC_TRUE;
                continue;
            }
            if (id == 2 && type == PQR_TC_STRUCT) { parse_time_unit(context, logical); continue; }
            break;
        case PQR_LOGICAL_INTEGER:
            if (id == 1 && type == PQR_TC_BYTE) { logical->bit_width = pqr_tin_byte(&context->tin); continue; }
            if (id == 2 && (type == PQR_TC_TRUE || type == PQR_TC_FALSE)) {
                logical->is_signed = type == PQR_TC_TRUE;
                continue;
            }
            break;
        default:
            break;
        }
        pqr_tin_skip(&context->tin, type, 0);
    }
}

static void parse_logical(parse_context *context, pqr_logical *logical)
{
    static const pqr_logical_kind kinds[] = {
        PQR_LOGICAL_NONE, PQR_LOGICAL_STRING, PQR_LOGICAL_MAP, PQR_LOGICAL_LIST, PQR_LOGICAL_ENUM,
        PQR_LOGICAL_DECIMAL, PQR_LOGICAL_DATE, PQR_LOGICAL_TIME, PQR_LOGICAL_TIMESTAMP, PQR_LOGICAL_NONE,
        PQR_LOGICAL_INTEGER, PQR_LOGICAL_UNKNOWN, PQR_LOGICAL_JSON, PQR_LOGICAL_BSON, PQR_LOGICAL_UUID,
        PQR_LOGICAL_FLOAT16, PQR_LOGICAL_VARIANT, PQR_LOGICAL_GEOMETRY, PQR_LOGICAL_GEOGRAPHY,
    };
    int16_t last = 0;
    uint8_t type;
    int16_t id;
    while (pqr_tin_field(&context->tin, &last, &type, &id)) {
        if (id > 0 && (size_t)id < sizeof(kinds) / sizeof(kinds[0]) && type == PQR_TC_STRUCT) {
            logical->kind = kinds[id];
            parse_logical_details(context, logical);
        } else {
            pqr_tin_skip(&context->tin, type, 0);
        }
    }
}

static void parse_schema_element(parse_context *context, pqr_schema_node *out)
{
    pqr_schema_node node = { .converted_type = -1, .parent = -1, .type = PQR_INT32 };
    bool has_type = false;
    int32_t physical = PQR_INT32;
    int32_t repetition = PQR_REQUIRED;
    int16_t last = 0;
    uint8_t type;
    int16_t id;
    while (pqr_tin_field(&context->tin, &last, &type, &id)) {
        switch (id) {
        case 1: physical = pqr_tin_i32(&context->tin); has_type = true; break;
        case 2: node.type_length = pqr_tin_i32(&context->tin); break;
        case 3: repetition = pqr_tin_i32(&context->tin); break;
        case 4: node.name = read_string(context); break;
        case 5: node.num_children = (uint32_t)pqr_tin_i32(&context->tin); break;
        case 6: node.converted_type = pqr_tin_i32(&context->tin); break;
        case 7: node.logical.scale = pqr_tin_i32(&context->tin); break;
        case 8: node.logical.precision = pqr_tin_i32(&context->tin); break;
        case 10:
            if (type == PQR_TC_STRUCT) {
                pqr_logical scale_precision = node.logical;
                parse_logical(context, &node.logical);
                if (node.logical.kind != PQR_LOGICAL_DECIMAL) {
                    node.logical.scale = scale_precision.scale;
                    node.logical.precision = scale_precision.precision;
                }
                break;
            }
            pqr_tin_skip(&context->tin, type, 0);
            break;
        default: pqr_tin_skip(&context->tin, type, 0); break;
        }
    }
    node.is_group = node.num_children > 0 || !has_type;
    if (!node.is_group && (physical < PQR_BOOLEAN || physical > PQR_FIXED_LEN_BYTE_ARRAY)) {
        context->status = PQR_ERR_UNSUPPORTED;
    }
    if (repetition < PQR_REQUIRED || repetition > PQR_REPEATED) {
        context->status = PQR_ERR_FORMAT;
    }
    node.type = (pqr_type)physical;
    node.repetition = (pqr_repetition)repetition;
    if (out) {
        *out = node;
    }
}

static void parse_statistics(parse_context *context, pqr_chunk_info *chunk)
{
    pqr_bytes legacy_min = { 0 };
    pqr_bytes legacy_max = { 0 };
    int16_t last = 0;
    uint8_t type;
    int16_t id;
    while (pqr_tin_field(&context->tin, &last, &type, &id)) {
        switch (id) {
        case 1: legacy_max = read_statistic(context); break;
        case 2: legacy_min = read_statistic(context); break;
        case 3: chunk->null_count = pqr_tin_i64(&context->tin); chunk->has_null_count = true; break;
        case 5: chunk->max = read_statistic(context); break;
        case 6: chunk->min = read_statistic(context); break;
        default: pqr_tin_skip(&context->tin, type, 0); break;
        }
    }
    if (!chunk->min.data && !chunk->max.data) {
        chunk->min = legacy_min;
        chunk->max = legacy_max;
    }
}

static void parse_column_metadata(parse_context *context, pqr_chunk_info *chunk)
{
    int16_t last = 0;
    uint8_t type;
    int16_t id;
    while (pqr_tin_field(&context->tin, &last, &type, &id)) {
        switch (id) {
        case 2:
            if (type == PQR_TC_LIST) {
                uint8_t element;
                uint32_t count = pqr_tin_list(&context->tin, &element);
                for (uint32_t i = 0; i < count && context->tin.status == PQR_OK; i++) {
                    int32_t encoding = pqr_tin_i32(&context->tin);
                    if (encoding >= 0 && encoding < 32) chunk->encodings |= 1u << encoding;
                }
                break;
            }
            pqr_tin_skip(&context->tin, type, 0);
            break;
        case 4: chunk->codec = (pqr_codec)pqr_tin_i32(&context->tin); break;
        case 5: chunk->num_values = pqr_tin_i64(&context->tin); break;
        case 6: chunk->total_uncompressed_size = pqr_tin_i64(&context->tin); break;
        case 7: chunk->total_compressed_size = pqr_tin_i64(&context->tin); break;
        case 9: chunk->data_page_offset = pqr_tin_i64(&context->tin); break;
        case 11: chunk->dictionary_page_offset = pqr_tin_i64(&context->tin); break;
        case 12:
            if (type == PQR_TC_STRUCT) {
                parse_statistics(context, chunk);
                break;
            }
            pqr_tin_skip(&context->tin, type, 0);
            break;
        default: pqr_tin_skip(&context->tin, type, 0); break;
        }
    }
}

static void parse_column_chunk(parse_context *context, pqr_chunk_info *out)
{
    pqr_chunk_info chunk = { .dictionary_page_offset = -1 };
    int16_t last = 0;
    uint8_t type;
    int16_t id;
    while (pqr_tin_field(&context->tin, &last, &type, &id)) {
        if (id == 1 && type == PQR_TC_BINARY) {
            if (pqr_tin_binary_length(&context->tin) > 0) {
                context->status = PQR_ERR_UNSUPPORTED;
            }
            continue;
        }
        if (id == 3 && type == PQR_TC_STRUCT) {
            parse_column_metadata(context, &chunk);
            continue;
        }
        if (id == 8 || id == 9) {
            context->status = PQR_ERR_UNSUPPORTED;
        }
        pqr_tin_skip(&context->tin, type, 0);
    }
    if (chunk.dictionary_page_offset < PQR_MIN_OFFSET) {
        chunk.dictionary_page_offset = -1;
    }
    if (out) {
        *out = chunk;
    }
}

static void parse_row_group(parse_context *context, pqr_row_group_entry *out)
{
    pqr_row_group_entry entry = { 0 };
    int16_t last = 0;
    uint8_t type;
    int16_t id;
    while (pqr_tin_field(&context->tin, &last, &type, &id)) {
        if (id == 1 && type == PQR_TC_LIST) {
            uint8_t element;
            entry.chunk_count = pqr_tin_list(&context->tin, &element);
            entry.chunks = arena_alloc(&context->memory, (size_t)entry.chunk_count * sizeof(pqr_chunk_info));
            for (uint32_t i = 0; i < entry.chunk_count && context_ok(context); i++) {
                parse_column_chunk(context, entry.chunks ? &entry.chunks[i] : NULL);
            }
            continue;
        }
        switch (id) {
        case 2: entry.info.total_byte_size = pqr_tin_i64(&context->tin); break;
        case 3: entry.info.num_rows = pqr_tin_i64(&context->tin); break;
        default: pqr_tin_skip(&context->tin, type, 0); break;
        }
    }
    if (out) {
        *out = entry;
    }
}

static void parse_file_metadata(parse_context *context)
{
    struct pqr_reader *reader = context->reader;
    int16_t last = 0;
    uint8_t type;
    int16_t id;
    while (context_ok(context) && pqr_tin_field(&context->tin, &last, &type, &id)) {
        if (id == 2 && type == PQR_TC_LIST) {
            uint8_t element;
            uint32_t count = pqr_tin_list(&context->tin, &element);
            pqr_schema_node *nodes = arena_alloc(&context->memory, (size_t)count * sizeof(pqr_schema_node));
            for (uint32_t i = 0; i < count && context_ok(context); i++) {
                pqr_schema_node node;
                parse_schema_element(context, &node);
                if (i > 0 && node.num_children == 0) {
                    context->leaf_count++;
                }
                if (nodes) {
                    nodes[i] = node;
                }
            }
            context->frames = arena_alloc(&context->memory, (size_t)count * sizeof(schema_frame));
            if (reader) {
                reader->schema = nodes;
                reader->schema_count = count;
            }
            continue;
        }
        if (id == 4 && type == PQR_TC_LIST) {
            uint8_t element;
            uint32_t count = pqr_tin_list(&context->tin, &element);
            pqr_row_group_entry *groups = arena_alloc(&context->memory, (size_t)count * sizeof(pqr_row_group_entry));
            for (uint32_t i = 0; i < count && context_ok(context); i++) {
                parse_row_group(context, groups ? &groups[i] : NULL);
            }
            if (reader) {
                reader->row_groups = groups;
                reader->row_group_count = count;
            }
            continue;
        }
        if (id == 3 && type == PQR_TC_I64) {
            int64_t rows = pqr_tin_i64(&context->tin);
            if (reader) reader->num_rows = rows;
            continue;
        }
        if (id == 6 && type == PQR_TC_BINARY) {
            const char *created_by = read_string(context);
            if (reader) reader->created_by = created_by;
            continue;
        }
        if (id == 8) {
            context->status = PQR_ERR_UNSUPPORTED;
        }
        pqr_tin_skip(&context->tin, type, 0);
    }
    context->columns = arena_alloc(&context->memory, (size_t)context->leaf_count * sizeof(pqr_column_info));
}

static pqr_status build_columns(struct pqr_reader *reader, uint32_t leaf_count, schema_frame *stack)
{
    if (reader->schema_count == 0) {
        return PQR_ERR_FORMAT;
    }
    pqr_schema_node *nodes = reader->schema;
    uint32_t depth = 0;
    uint32_t next = 1;
    uint32_t leaf = 0;
    nodes[0].parent = -1;
    stack[depth++] = (schema_frame){ 0, nodes[0].num_children, 0, 0 };
    while (depth > 0) {
        schema_frame *top = &stack[depth - 1];
        if (top->remaining == 0) {
            depth--;
            continue;
        }
        if (next >= reader->schema_count) {
            return PQR_ERR_FORMAT;
        }
        top->remaining--;
        uint32_t child = next++;
        pqr_schema_node *node = &nodes[child];
        node->parent = (int32_t)top->index;
        uint16_t definition = (uint16_t)(top->definition + (node->repetition != PQR_REQUIRED ? 1 : 0));
        uint16_t repetition = (uint16_t)(top->repetition + (node->repetition == PQR_REPEATED ? 1 : 0));
        if (node->num_children > 0) {
            if (depth >= reader->schema_count) {
                return PQR_ERR_FORMAT;
            }
            stack[depth++] = (schema_frame){ child, node->num_children, definition, repetition };
            continue;
        }
        if (leaf >= leaf_count) {
            return PQR_ERR_FORMAT;
        }
        reader->columns[leaf++] = (pqr_column_info){
            .node = node,
            .type = node->type,
            .type_length = node->type_length,
            .max_definition_level = definition,
            .max_repetition_level = repetition,
        };
    }
    if (next != reader->schema_count || leaf != leaf_count) {
        return PQR_ERR_FORMAT;
    }
    reader->column_count = leaf_count;
    return PQR_OK;
}

static pqr_status validate_chunks(const struct pqr_reader *reader)
{
    for (uint32_t group = 0; group < reader->row_group_count; group++) {
        const pqr_row_group_entry *entry = &reader->row_groups[group];
        if (entry->chunk_count != reader->column_count) {
            return PQR_ERR_FORMAT;
        }
        for (uint32_t column = 0; column < entry->chunk_count; column++) {
            const pqr_chunk_info *chunk = &entry->chunks[column];
            if (chunk->total_compressed_size == 0) {
                continue;
            }
            int64_t start = pqr_chunk_start(chunk);
            if (start < PQR_MIN_OFFSET || chunk->total_compressed_size < 0
                || (uint64_t)start + (uint64_t)chunk->total_compressed_size > reader->source.size) {
                return PQR_ERR_FORMAT;
            }
        }
    }
    return PQR_OK;
}

static pqr_status read_footer_range(const pqr_source *source, uint64_t *offset, uint32_t *length)
{
    if (!source || !source->read || source->size < MIN_FILE_SIZE) {
        return PQR_ERR_ARGUMENT;
    }
    uint8_t head[4];
    uint8_t tail[8];
    pqr_status status = source->read(source->context, 0, head, sizeof(head));
    if (status == PQR_OK) {
        status = source->read(source->context, source->size - sizeof(tail), tail, sizeof(tail));
    }
    if (status != PQR_OK) {
        return status;
    }
    if (memcmp(tail + 4, "PARE", 4) == 0) {
        return PQR_ERR_UNSUPPORTED;
    }
    if (memcmp(head, "PAR1", 4) != 0 || memcmp(tail + 4, "PAR1", 4) != 0) {
        return PQR_ERR_FORMAT;
    }
    *length = pqr_load32(tail);
    if ((uint64_t)*length + sizeof(tail) + sizeof(head) > source->size) {
        return PQR_ERR_FORMAT;
    }
    *offset = source->size - sizeof(tail) - *length;
    return PQR_OK;
}

static pqr_status parse_footer(const pqr_source *source, struct pqr_reader *reader, uint8_t *memory, size_t capacity,
                               size_t *used)
{
    uint64_t offset;
    uint32_t length;
    pqr_status status = read_footer_range(source, &offset, &length);
    if (status != PQR_OK) {
        return status;
    }
    uint8_t window[FOOTER_WINDOW];
    parse_context context = {
        .memory = { .base = memory, .capacity = capacity, .measure = reader == NULL },
        .reader = reader,
    };
    pqr_tin_source(&context.tin, source, offset, length, window, sizeof(window));
    parse_file_metadata(&context);
    status = context_status(&context);
    *used = context.memory.used;
    if (status != PQR_OK || !reader) {
        return status;
    }
    if (!context.frames || (context.leaf_count > 0 && !context.columns)) {
        return PQR_ERR_FORMAT;
    }
    reader->columns = context.columns;
    status = build_columns(reader, context.leaf_count, context.frames);
    return status == PQR_OK ? validate_chunks(reader) : status;
}

static size_t reader_size(void)
{
    return (sizeof(struct pqr_reader) + 7u) & ~(size_t)7u;
}

pqr_status pqr_memory_required(const pqr_source *source, size_t *bytes)
{
    if (!bytes) {
        return PQR_ERR_ARGUMENT;
    }
    size_t used = 0;
    pqr_status status = parse_footer(source, NULL, NULL, 0, &used);
    *bytes = reader_size() + used;
    return status;
}

pqr_status pqr_open(pqr_reader **out, const pqr_source *source, void *memory, size_t memory_size)
{
    if (!out || !source || !memory || ((uintptr_t)memory & 7u) != 0) {
        return PQR_ERR_ARGUMENT;
    }
    size_t required = 0;
    pqr_status status = pqr_memory_required(source, &required);
    if (status != PQR_OK) {
        return status;
    }
    if (memory_size < required) {
        return PQR_ERR_MEMORY;
    }
    struct pqr_reader *reader = memory;
    memset(reader, 0, sizeof(*reader));
    reader->source = *source;
    size_t used = 0;
    status = parse_footer(source, reader, (uint8_t *)memory + reader_size(), required - reader_size(), &used);
    if (status != PQR_OK) {
        return status;
    }
    *out = reader;
    return PQR_OK;
}

int64_t pqr_num_rows(const pqr_reader *reader)
{
    return reader->num_rows;
}

const char *pqr_created_by(const pqr_reader *reader)
{
    return reader->created_by ? reader->created_by : "";
}

size_t pqr_schema_count(const pqr_reader *reader)
{
    return reader->schema_count;
}

const pqr_schema_node *pqr_schema_node_at(const pqr_reader *reader, size_t index)
{
    return index < reader->schema_count ? &reader->schema[index] : NULL;
}

size_t pqr_column_count(const pqr_reader *reader)
{
    return reader->column_count;
}

const pqr_column_info *pqr_column_at(const pqr_reader *reader, size_t index)
{
    return index < reader->column_count ? &reader->columns[index] : NULL;
}

size_t pqr_row_group_count(const pqr_reader *reader)
{
    return reader->row_group_count;
}

const pqr_row_group_info *pqr_row_group_at(const pqr_reader *reader, size_t index)
{
    return index < reader->row_group_count ? &reader->row_groups[index].info : NULL;
}

const pqr_chunk_info *pqr_chunk_at(const pqr_reader *reader, size_t row_group, size_t column)
{
    if (row_group >= reader->row_group_count || column >= reader->column_count) {
        return NULL;
    }
    return &reader->row_groups[row_group].chunks[column];
}

size_t pqr_column_path(const pqr_reader *reader, size_t index, char *buffer, size_t capacity)
{
    const pqr_column_info *column = pqr_column_at(reader, index);
    if (!column || capacity == 0) {
        return 0;
    }
    const pqr_schema_node *chain[64];
    size_t depth = 0;
    for (const pqr_schema_node *node = column->node; node && node->parent >= 0 && depth < 64;
         node = &reader->schema[node->parent]) {
        chain[depth++] = node;
    }
    size_t length = 0;
    for (size_t i = depth; i-- > 0;) {
        const char *name = chain[i]->name ? chain[i]->name : "";
        size_t part = strlen(name);
        if (length > 0 && length + 1 < capacity) buffer[length++] = '.';
        size_t copy = part < capacity - 1 - length ? part : capacity - 1 - length;
        memcpy(buffer + length, name, copy);
        length += copy;
    }
    buffer[length] = '\0';
    return length;
}

static pqr_status memory_read(void *context, uint64_t offset, uint8_t *data, size_t length)
{
    memcpy(data, (const uint8_t *)context + offset, length);
    return PQR_OK;
}

static const uint8_t *memory_map(void *context, uint64_t offset, size_t length)
{
    (void)length;
    return (const uint8_t *)context + offset;
}

pqr_source pqr_memory_source(const uint8_t *data, size_t size)
{
    return (pqr_source){ .context = (void *)data, .read = memory_read, .map = memory_map, .size = size };
}

const char *pqr_status_name(pqr_status status)
{
    switch (status) {
    case PQR_OK: return "ok";
    case PQR_ERR_ARGUMENT: return "invalid argument";
    case PQR_ERR_MEMORY: return "insufficient memory";
    case PQR_ERR_IO: return "io error";
    case PQR_ERR_FORMAT: return "invalid format";
    case PQR_ERR_UNSUPPORTED: return "unsupported feature";
    }
    return "unknown";
}
