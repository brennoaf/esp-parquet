#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "pqr.h"

#define LEVELS 1024u
#define NO_COLUMN UINT32_MAX
#define MAX_GROUP_COLUMNS 32u

enum { OP_EQ = 1, OP_NE, OP_LT, OP_LE, OP_GT, OP_GE, OP_IN, OP_IS_NULL, OP_NOT_NULL };
enum { KIND_NONE = 0, KIND_REAL, KIND_INTEGER, KIND_TEXT, KIND_FLAG, KIND_INTEGER_SET, KIND_TEXT_SET };
enum { MODE_SELECT = 1, MODE_AGGREGATE = 2 };
enum { MEASURE_COUNT_ROWS = 1, MEASURE_COUNT, MEASURE_SUM, MEASURE_MIN, MEASURE_MAX };

__attribute__((import_module("env"), import_name("pqq_host_read")))
extern int32_t pqq_host_read(uint32_t handle, double offset, uint8_t *data, uint32_t length);

typedef union {
    pqr_bytes strings[LEVELS];
    int64_t integers[LEVELS];
    double reals[LEVELS];
} value_buffer;

typedef struct {
    pqr_column *column;
    void *memory;
    size_t bytes;
    const pqr_column_info *info;
    uint32_t index;
    bool active;
    bool unsigned_values;
    uint16_t definition[LEVELS];
    value_buffer buffer;
    pqr_batch batch;
    size_t level;
    size_t value;
} cursor;

typedef struct {
    uint8_t *data;
    size_t length;
    size_t capacity;
} buffer;

typedef struct {
    uint32_t *slots;
    size_t capacity;
    size_t count;
    uint32_t *offsets;
    uint32_t *lengths;
    buffer arena;
} string_table;

typedef struct {
    uint64_t *keys;
    uint8_t *used;
    size_t mask;
    int64_t smallest;
    int64_t largest;
} integer_set;

typedef struct {
    uint32_t op;
    uint32_t column;
    uint8_t kind;
    int64_t integer;
    double real;
    bool flag;
    bool unsigned_values;
    pqr_bytes text;
    integer_set integers;
    string_table texts;
} filter;

typedef struct {
    uint8_t op;
    uint32_t column;
    pqr_bytes name;
} measure;

typedef struct {
    const char *name;
    uint32_t name_length;
    uint8_t type;
    uint8_t logical;
    bool nullable;
    bool unsigned_values;
    buffer values;
    buffer valid;
    string_table strings;
    uint32_t rows;
} out_column;

typedef struct {
    pqr_reader *reader;
    void *reader_memory;
    size_t reader_bytes;
    uint32_t column_count;
    uint32_t *columns;
    uint32_t filter_count;
    filter *filters;
    uint8_t mode;
    uint32_t select_count;
    uint32_t *selects;
    uint32_t group_count;
    uint32_t *groups;
    uint32_t measure_count;
    measure *measures;
    out_column *outputs;
    uint32_t output_count;
    uint8_t *selection;
    size_t selection_bytes;
    cursor *cursors;
    uint32_t cursor_count;
    uint32_t *group_slots;
    size_t group_capacity;
    size_t group_total;
    int64_t *group_keys;
    uint32_t *group_nulls;
    double *measure_values;
    int64_t *measure_counts;
    size_t group_storage;
} query;

static size_t allocated;
static size_t peak;
static buffer output;
static char last_error[256];
static uint32_t stat_groups;
static uint32_t stat_skipped;
static double stat_selected;

static void *reserve(size_t bytes)
{
    void *memory = malloc(bytes ? bytes : 1u);
    if (memory) {
        allocated += bytes;
        if (allocated > peak) peak = allocated;
    }
    return memory;
}

static void release(void *memory, size_t bytes)
{
    if (memory) {
        allocated -= bytes;
        free(memory);
    }
}

static void *reserve_zero(size_t bytes)
{
    void *memory = reserve(bytes);
    if (memory) memset(memory, 0, bytes);
    return memory;
}

static bool grow(buffer *target, size_t extra)
{
    if (target->length + extra <= target->capacity) return true;
    size_t capacity = target->capacity ? target->capacity : 4096u;
    while (capacity < target->length + extra) capacity *= 2u;
    uint8_t *data = reserve(capacity);
    if (!data) return false;
    if (target->length) memcpy(data, target->data, target->length);
    release(target->data, target->capacity);
    target->data = data;
    target->capacity = capacity;
    return true;
}

static bool append(buffer *target, const void *data, size_t length)
{
    if (!grow(target, length)) return false;
    memcpy(target->data + target->length, data, length);
    target->length += length;
    return true;
}

static bool append_zero(buffer *target, size_t length)
{
    if (!grow(target, length)) return false;
    memset(target->data + target->length, 0, length);
    target->length += length;
    return true;
}

static void buffer_free(buffer *target)
{
    release(target->data, target->capacity);
    *target = (buffer){0};
}

void *pqq_alloc(size_t bytes) { return reserve(bytes); }
void pqq_free(void *memory, size_t bytes) { release(memory, bytes); }
size_t pqq_peak(void) { return peak; }
void pqq_reset_peak(void) { peak = allocated; }
size_t pqq_allocated(void) { return allocated; }
uint8_t *pqq_output(void) { return output.data; }
size_t pqq_output_size(void) { return output.length; }
void pqq_output_release(void) { buffer_free(&output); }
const char *pqq_error(void) { return last_error; }
uint32_t pqq_row_groups(void) { return stat_groups; }
uint32_t pqq_skipped_row_groups(void) { return stat_skipped; }
double pqq_selected_rows(void) { return stat_selected; }

static size_t copy_text(size_t position, const char *text)
{
    while (text && *text && position + 1u < sizeof(last_error)) last_error[position++] = *text++;
    last_error[position] = 0;
    return position;
}

static pqr_status fail(pqr_status status, const char *message, const char *detail)
{
    size_t position = copy_text(0, message);
    if (detail) copy_text(copy_text(position, ": "), detail);
    return status;
}

static uint32_t hash_bytes(const uint8_t *data, uint32_t length)
{
    uint32_t hash = UINT32_C(2166136261);
    for (uint32_t i = 0; i < length; i++) hash = (hash ^ data[i]) * UINT32_C(16777619);
    return hash;
}

static uint64_t hash_integer(uint64_t value)
{
    value ^= value >> 33;
    value *= UINT64_C(0xff51afd7ed558ccd);
    value ^= value >> 33;
    value *= UINT64_C(0xc4ceb9fe1a85ec53);
    value ^= value >> 33;
    return value;
}

static void strings_free(string_table *table)
{
    release(table->slots, table->capacity * sizeof(uint32_t));
    release(table->offsets, table->capacity * sizeof(uint32_t));
    release(table->lengths, table->capacity * sizeof(uint32_t));
    buffer_free(&table->arena);
    *table = (string_table){0};
}

static bool strings_allocate(string_table *table, size_t capacity)
{
    table->slots = reserve_zero(capacity * sizeof(uint32_t));
    table->offsets = reserve(capacity * sizeof(uint32_t));
    table->lengths = reserve(capacity * sizeof(uint32_t));
    table->capacity = capacity;
    return table->slots && table->offsets && table->lengths;
}

static int64_t strings_find(const string_table *table, const uint8_t *data, uint32_t length, size_t *slot)
{
    size_t mask = table->capacity - 1u;
    size_t index = hash_bytes(data, length) & mask;
    while (table->slots[index]) {
        uint32_t id = table->slots[index] - 1u;
        if (table->lengths[id] == length && memcmp(table->arena.data + table->offsets[id], data, length) == 0) return id;
        index = (index + 1u) & mask;
    }
    *slot = index;
    return -1;
}

static bool strings_rehash(string_table *table)
{
    string_table bigger = {0};
    if (!strings_allocate(&bigger, table->capacity * 2u)) { strings_free(&bigger); return false; }
    bigger.arena = table->arena;
    table->arena = (buffer){0};
    for (size_t id = 0; id < table->count; id++) {
        size_t slot = 0;
        strings_find(&bigger, bigger.arena.data + table->offsets[id], table->lengths[id], &slot);
        bigger.slots[slot] = (uint32_t)id + 1u;
        bigger.offsets[id] = table->offsets[id];
        bigger.lengths[id] = table->lengths[id];
    }
    bigger.count = table->count;
    strings_free(table);
    *table = bigger;
    return true;
}

static int64_t strings_insert(string_table *table, const uint8_t *data, uint32_t length)
{
    if (!table->capacity && !strings_allocate(table, 64u)) return -1;
    size_t slot = 0;
    int64_t found = strings_find(table, data, length, &slot);
    if (found >= 0) return found;
    if ((table->count + 1u) * 2u > table->capacity) {
        if (!strings_rehash(table)) return -1;
        strings_find(table, data, length, &slot);
    }
    size_t offset = table->arena.length;
    if (!append(&table->arena, data, length)) return -1;
    table->offsets[table->count] = (uint32_t)offset;
    table->lengths[table->count] = length;
    table->slots[slot] = (uint32_t)table->count + 1u;
    return (int64_t)table->count++;
}

static bool strings_contains(const string_table *table, const pqr_bytes *text)
{
    size_t slot = 0;
    return table->capacity && strings_find(table, text->data, text->length, &slot) >= 0;
}

static void integers_free(integer_set *set)
{
    if (set->keys) release(set->keys, (set->mask + 1u) * sizeof(uint64_t));
    if (set->used) release(set->used, set->mask + 1u);
    *set = (integer_set){0};
}

static bool integers_contains(const integer_set *set, int64_t value)
{
    size_t index = (size_t)hash_integer((uint64_t)value) & set->mask;
    while (set->used[index]) {
        if (set->keys[index] == (uint64_t)value) return true;
        index = (index + 1u) & set->mask;
    }
    return false;
}

typedef struct {
    const uint8_t *data;
    size_t length;
    size_t position;
    bool ok;
} plan_reader;

static bool plan_take(plan_reader *plan, void *target, size_t length)
{
    if (!plan->ok || plan->length - plan->position < length) { plan->ok = false; return false; }
    memcpy(target, plan->data + plan->position, length);
    plan->position += length;
    return true;
}

static uint8_t plan_u8(plan_reader *plan) { uint8_t value = 0; plan_take(plan, &value, 1); return value; }
static uint32_t plan_u32(plan_reader *plan) { uint32_t value = 0; plan_take(plan, &value, 4); return value; }
static int64_t plan_i64(plan_reader *plan) { int64_t value = 0; plan_take(plan, &value, 8); return value; }
static double plan_f64(plan_reader *plan) { double value = 0; plan_take(plan, &value, 8); return value; }

static pqr_bytes plan_text(plan_reader *plan)
{
    uint32_t length = plan_u32(plan);
    if (!plan->ok || plan->length - plan->position < length) { plan->ok = false; return (pqr_bytes){0}; }
    pqr_bytes text = { plan->data + plan->position, length };
    plan->position += length;
    return text;
}

static bool supported(pqr_type type)
{
    return type == PQR_BOOLEAN || type == PQR_INT32 || type == PQR_INT64 || type == PQR_FLOAT || type == PQR_DOUBLE || type == PQR_BYTE_ARRAY;
}

static bool integral(pqr_type type) { return type == PQR_INT32 || type == PQR_INT64; }

static bool unsigned_column(const pqr_column_info *info)
{
    const pqr_schema_node *node = info->node;
    return integral(info->type) && ((node->logical.kind == PQR_LOGICAL_INTEGER && !node->logical.is_signed) || (node->converted_type >= 11 && node->converted_type <= 14));
}

static bool decimal_column(const pqr_column_info *info)
{
    return info->node->logical.kind == PQR_LOGICAL_DECIMAL || info->node->converted_type == 5;
}

static pqr_status check_column(const pqr_column_info *info)
{
    if (info->max_repetition_level != 0 || !supported(info->type)) return fail(PQR_ERR_UNSUPPORTED, "unsupported column type", info->node->name);
    if (decimal_column(info)) return fail(PQR_ERR_UNSUPPORTED, "decimal column not supported", info->node->name);
    return PQR_OK;
}

static int64_t whole_value(pqr_type type, bool unsigned_values, const void *value)
{
    if (type == PQR_INT32) return unsigned_values ? (int64_t)*(const uint32_t *)value : *(const int32_t *)value;
    return *(const int64_t *)value;
}

static bool beyond_signed(pqr_type type, bool unsigned_values, int64_t whole)
{
    return type == PQR_INT64 && whole < 0 && unsigned_values;
}

static pqr_status resolve_column(query *q, pqr_bytes name, uint32_t *index)
{
    size_t count = pqr_column_count(q->reader);
    for (size_t i = 0; i < count; i++) {
        const pqr_column_info *info = pqr_column_at(q->reader, i);
        const char *candidate = info->node->name;
        if (strlen(candidate) == name.length && memcmp(candidate, name.data, name.length) == 0) {
            pqr_status status = check_column(info);
            if (status != PQR_OK) return status;
            *index = (uint32_t)i;
            return PQR_OK;
        }
    }
    char missing[128];
    size_t length = name.length < sizeof(missing) - 1u ? name.length : sizeof(missing) - 1u;
    memcpy(missing, name.data, length);
    missing[length] = 0;
    return fail(PQR_ERR_ARGUMENT, "unknown column", missing);
}

static pqr_status plan_column(query *q, plan_reader *plan, uint32_t *column)
{
    uint32_t reference = plan_u32(plan);
    if (!plan->ok || reference >= q->column_count) return fail(PQR_ERR_ARGUMENT, "invalid column reference", NULL);
    *column = q->columns[reference];
    return PQR_OK;
}

static pqr_status parse_filter(query *q, plan_reader *plan, filter *target)
{
    pqr_status status = plan_column(q, plan, &target->column);
    if (status != PQR_OK) return status;
    target->op = plan_u8(plan);
    target->kind = plan_u8(plan);
    switch (target->kind) {
    case KIND_NONE: break;
    case KIND_REAL: target->real = plan_f64(plan); break;
    case KIND_INTEGER: target->integer = plan_i64(plan); target->real = (double)target->integer; break;
    case KIND_TEXT: target->text = plan_text(plan); break;
    case KIND_FLAG: target->flag = plan_u8(plan) != 0; break;
    case KIND_INTEGER_SET: {
        uint32_t count = plan_u32(plan);
        if (!plan->ok || count > (plan->length - plan->position) / 8u) return fail(PQR_ERR_ARGUMENT, "invalid set", NULL);
        size_t capacity = 16u;
        while (capacity < (size_t)count * 2u + 1u) capacity *= 2u;
        target->integers.keys = reserve(capacity * sizeof(uint64_t));
        target->integers.used = reserve_zero(capacity);
        if (!target->integers.keys || !target->integers.used) return fail(PQR_ERR_MEMORY, "out of memory for set", NULL);
        target->integers.mask = capacity - 1u;
        target->integers.smallest = INT64_MAX;
        target->integers.largest = INT64_MIN;
        for (uint32_t i = 0; i < count; i++) {
            int64_t value = plan_i64(plan);
            size_t index = (size_t)hash_integer((uint64_t)value) & target->integers.mask;
            while (target->integers.used[index] && target->integers.keys[index] != (uint64_t)value) index = (index + 1u) & target->integers.mask;
            target->integers.used[index] = 1;
            target->integers.keys[index] = (uint64_t)value;
            if (value < target->integers.smallest) target->integers.smallest = value;
            if (value > target->integers.largest) target->integers.largest = value;
        }
        break;
    }
    case KIND_TEXT_SET: {
        uint32_t count = plan_u32(plan);
        if (!plan->ok) return fail(PQR_ERR_ARGUMENT, "invalid set", NULL);
        if (!strings_allocate(&target->texts, 64u)) return fail(PQR_ERR_MEMORY, "out of memory for set", NULL);
        for (uint32_t i = 0; i < count; i++) {
            pqr_bytes text = plan_text(plan);
            if (!plan->ok) return fail(PQR_ERR_ARGUMENT, "invalid set", NULL);
            if (strings_insert(&target->texts, text.data, text.length) < 0) return fail(PQR_ERR_MEMORY, "out of memory for set", NULL);
        }
        break;
    }
    default: return fail(PQR_ERR_ARGUMENT, "unknown operand", NULL);
    }
    if (!plan->ok || target->op < OP_EQ || target->op > OP_NOT_NULL) return fail(PQR_ERR_ARGUMENT, "invalid filter", NULL);
    const pqr_column_info *target_info = pqr_column_at(q->reader, target->column);
    pqr_type type = target_info->type;
    target->unsigned_values = unsigned_column(target_info);
    bool needs_operand = target->op != OP_IS_NULL && target->op != OP_NOT_NULL;
    bool set = target->kind == KIND_INTEGER_SET || target->kind == KIND_TEXT_SET;
    if (needs_operand && (target->op == OP_IN) != set) return fail(PQR_ERR_ARGUMENT, "operand does not match operator", NULL);
    if (!needs_operand) return PQR_OK;
    if (type == PQR_BYTE_ARRAY && target->kind != KIND_TEXT && target->kind != KIND_TEXT_SET) return fail(PQR_ERR_ARGUMENT, "text column requires text", NULL);
    if (type == PQR_BOOLEAN && (target->kind != KIND_FLAG || (target->op != OP_EQ && target->op != OP_NE))) return fail(PQR_ERR_ARGUMENT, "boolean column accepts only equal and not equal", NULL);
    if ((integral(type) || type == PQR_FLOAT || type == PQR_DOUBLE) && target->kind != KIND_REAL && target->kind != KIND_INTEGER && target->kind != KIND_INTEGER_SET) return fail(PQR_ERR_ARGUMENT, "numeric column requires a number", NULL);
    return PQR_OK;
}

static int compare_numbers(const filter *f, bool integer_value, int64_t whole, double real)
{
    if (integer_value && f->kind == KIND_INTEGER) return whole < f->integer ? -1 : whole > f->integer;
    double left = integer_value ? (double)whole : real;
    if (left < f->real) return -1;
    if (left > f->real) return 1;
    if (left == f->real) return 0;
    return 2;
}

static int compare_text(const pqr_bytes *value, const pqr_bytes *operand)
{
    uint32_t shared = value->length < operand->length ? value->length : operand->length;
    int result = shared ? memcmp(value->data, operand->data, shared) : 0;
    if (result) return result < 0 ? -1 : 1;
    return value->length < operand->length ? -1 : value->length > operand->length;
}

static bool ordered(uint32_t op, int comparison)
{
    if (comparison == 2) return op == OP_NE;
    switch (op) {
    case OP_EQ: return comparison == 0;
    case OP_NE: return comparison != 0;
    case OP_LT: return comparison < 0;
    case OP_LE: return comparison <= 0;
    case OP_GT: return comparison > 0;
    case OP_GE: return comparison >= 0;
    default: return false;
    }
}

static bool test_value(const filter *f, pqr_type type, const void *value)
{
    if (f->op == OP_IS_NULL) return value == NULL;
    if (f->op == OP_NOT_NULL) return value != NULL;
    if (!value) return false;
    switch (type) {
    case PQR_BOOLEAN: return (*(const bool *)value == f->flag) == (f->op == OP_EQ);
    case PQR_BYTE_ARRAY:
        if (f->op == OP_IN) return strings_contains(&f->texts, value);
        return ordered(f->op, compare_text(value, &f->text));
    case PQR_INT32:
    case PQR_INT64: {
        int64_t whole = whole_value(type, f->unsigned_values, value);
        if (f->op == OP_IN) return integers_contains(&f->integers, whole);
        if (beyond_signed(type, f->unsigned_values, whole)) return ordered(f->op, f->kind == KIND_INTEGER ? 1 : compare_numbers(f, false, 0, (double)(uint64_t)whole));
        return ordered(f->op, compare_numbers(f, true, whole, 0));
    }
    case PQR_FLOAT:
    case PQR_DOUBLE: {
        double real = type == PQR_FLOAT ? *(const float *)value : *(const double *)value;
        if (f->op == OP_IN) return real == floor(real) && fabs(real) < 9007199254740992.0 && integers_contains(&f->integers, (int64_t)real);
        return ordered(f->op, compare_numbers(f, false, 0, real));
    }
    default: return false;
    }
}

static bool statistic(const pqr_bytes *raw, pqr_type type, bool *integer_value, int64_t *whole, double *real)
{
    if (type == PQR_INT32 && raw->length == 4) { int32_t v; memcpy(&v, raw->data, 4); *whole = v; *integer_value = true; return true; }
    if (type == PQR_INT64 && raw->length == 8) { memcpy(whole, raw->data, 8); *integer_value = true; return true; }
    if (type == PQR_FLOAT && raw->length == 4) { float v; memcpy(&v, raw->data, 4); *real = v; *integer_value = false; return !isnan(*real); }
    if (type == PQR_DOUBLE && raw->length == 8) { memcpy(real, raw->data, 8); *integer_value = false; return !isnan(*real); }
    return false;
}

static bool filter_excludes_group(const query *q, const filter *f, size_t group)
{
    const pqr_chunk_info *chunk = pqr_chunk_at(q->reader, group, f->column);
    if (!chunk) return false;
    if (chunk->has_null_count) {
        if (f->op == OP_IS_NULL) return chunk->null_count == 0;
        if (f->op == OP_NOT_NULL) return chunk->null_count == chunk->num_values;
        if (chunk->null_count == chunk->num_values) return true;
    }
    pqr_type type = pqr_column_at(q->reader, f->column)->type;
    if (f->unsigned_values) return false;
    bool low_integer = false, high_integer = false;
    int64_t low_whole = 0, high_whole = 0;
    double low_real = 0, high_real = 0;
    if (!statistic(&chunk->min, type, &low_integer, &low_whole, &low_real) || !statistic(&chunk->max, type, &high_integer, &high_whole, &high_real)) return false;
    if (f->op == OP_IN) {
        if (f->kind != KIND_INTEGER_SET || !f->integers.mask) return false;
        double low = low_integer ? (double)low_whole : low_real;
        double high = high_integer ? (double)high_whole : high_real;
        return (double)f->integers.largest < low || (double)f->integers.smallest > high;
    }
    int low = compare_numbers(f, low_integer, low_whole, low_real);
    int high = compare_numbers(f, high_integer, high_whole, high_real);
    if (low == 2 || high == 2) return false;
    switch (f->op) {
    case OP_EQ: return low > 0 || high < 0;
    case OP_LT: return low >= 0;
    case OP_LE: return low > 0;
    case OP_GT: return high <= 0;
    case OP_GE: return high < 0;
    case OP_NE: return low == 0 && high == 0;
    default: return false;
    }
}

static void cursor_free(cursor *target)
{
    release(target->memory, target->bytes);
    target->memory = NULL;
    target->bytes = 0;
}

static pqr_status cursor_open(cursor *out, const pqr_reader *reader, size_t group, size_t column)
{
    size_t required;
    pqr_status status = pqr_column_memory_required(reader, group, column, &required);
    if (status != PQR_OK) return status;
    if (required > out->bytes) {
        cursor_free(out);
        out->memory = reserve(required);
        if (!out->memory) return PQR_ERR_MEMORY;
        out->bytes = required;
    }
    out->info = pqr_column_at(reader, column);
    out->index = (uint32_t)column;
    out->active = true;
    out->unsigned_values = unsigned_column(out->info);
    out->batch = (pqr_batch){0};
    out->level = out->value = 0;
    return pqr_column_open(reader, group, column, out->memory, out->bytes, &out->column);
}

static pqr_status next_value(cursor *source, const void **value)
{
    if (source->level == source->batch.levels) {
        pqr_status status = pqr_column_read(source->column, LEVELS, source->definition, NULL, &source->buffer, &source->batch);
        if (status != PQR_OK) return status;
        source->level = source->value = 0;
        if (!source->batch.levels) return PQR_ERR_FORMAT;
    }
    bool present = source->info->max_definition_level == 0 || source->definition[source->level] == source->info->max_definition_level;
    source->level++;
    *value = present ? (const uint8_t *)&source->buffer + source->value++ * pqr_value_size(source->info->type) : NULL;
    return PQR_OK;
}

static bool selected(const query *q, int64_t row) { return (q->selection[row >> 3] >> (row & 7)) & 1u; }

static bool any_selected(const query *q, int64_t start, size_t count)
{
    int64_t end = start + (int64_t)count;
    int64_t row = start;
    while (row < end && (row & 7)) if (selected(q, row++)) return true;
    while (row + 8 <= end) { if (q->selection[row >> 3]) return true; row += 8; }
    while (row < end) if (selected(q, row++)) return true;
    return false;
}

static bool all_selected(const query *q, int64_t start, size_t count)
{
    int64_t end = start + (int64_t)count;
    int64_t row = start;
    while (row < end && (row & 7)) if (!selected(q, row++)) return false;
    while (row + 8 <= end) { if (q->selection[row >> 3] != 0xFF) return false; row += 8; }
    while (row < end) if (!selected(q, row++)) return false;
    return true;
}

static pqr_status read_batch(cursor *source, int64_t remaining, size_t *count)
{
    pqr_status status = pqr_column_read(source->column, LEVELS, source->definition, NULL, &source->buffer, &source->batch);
    if (status != PQR_OK) return status;
    if (!source->batch.levels || (int64_t)source->batch.levels > remaining) return PQR_ERR_FORMAT;
    *count = source->batch.levels;
    return PQR_OK;
}

static pqr_status apply_filter(query *q, size_t group, int64_t rows, const filter *f, bool first, int64_t *count)
{
    cursor *source = &q->cursors[0];
    pqr_status status = cursor_open(source, q->reader, group, f->column);
    if (status != PQR_OK) return status;
    pqr_type type = source->info->type;
    uint16_t defined = source->info->max_definition_level;
    size_t width = pqr_value_size(type);
    int64_t row = 0;
    while (row < rows) {
        size_t levels;
        status = read_batch(source, rows - row, &levels);
        if (status != PQR_OK) return status;
        if (!first && !any_selected(q, row, levels)) { row += (int64_t)levels; continue; }
        const uint8_t *values = (const uint8_t *)&source->buffer;
        size_t next = 0;
        for (size_t i = 0; i < levels; i++, row++) {
            const void *value = defined == 0 || source->definition[i] == defined ? values + next++ * width : NULL;
            if (!first && !selected(q, row)) continue;
            bool keep = test_value(f, type, value);
            if (first && keep) { q->selection[row >> 3] |= (uint8_t)(1u << (row & 7)); (*count)++; }
            if (!first && !keep) { q->selection[row >> 3] &= (uint8_t)~(1u << (row & 7)); (*count)--; }
        }
    }
    return PQR_OK;
}

static size_t value_width(uint8_t type)
{
    switch (type) {
    case PQR_BOOLEAN: return 1;
    case PQR_INT32: case PQR_FLOAT: case PQR_BYTE_ARRAY: return 4;
    default: return 8;
    }
}

static bool out_append(out_column *column, const void *value)
{
    if (column->nullable) {
        uint8_t flag = value ? 1 : 0;
        if (!append(&column->valid, &flag, 1)) return false;
    }
    column->rows++;
    if (!value) return append_zero(&column->values, value_width(column->type));
    switch (column->type) {
    case PQR_BOOLEAN: { uint8_t flag = *(const bool *)value ? 1 : 0; return append(&column->values, &flag, 1); }
    case PQR_BYTE_ARRAY: {
        const pqr_bytes *text = value;
        int64_t id = strings_insert(&column->strings, text->data, text->length);
        if (id < 0) return false;
        uint32_t code = (uint32_t)id;
        return append(&column->values, &code, 4);
    }
    default: return append(&column->values, value, value_width(column->type));
    }
}

static bool out_append_block(out_column *column, const uint8_t *values, size_t count, size_t width)
{
    if (column->nullable) {
        if (!grow(&column->valid, count)) return false;
        memset(column->valid.data + column->valid.length, 1, count);
        column->valid.length += count;
    }
    column->rows += (uint32_t)count;
    return append(&column->values, values, count * width);
}

static void out_free(out_column *column)
{
    buffer_free(&column->values);
    buffer_free(&column->valid);
    strings_free(&column->strings);
}

static pqr_status select_group(query *q, size_t group, int64_t rows)
{
    int64_t last = rows - 1;
    while (last >= 0 && !selected(q, last)) last--;
    for (uint32_t i = 0; i < q->select_count; i++) {
        cursor *source = &q->cursors[0];
        pqr_status status = cursor_open(source, q->reader, group, q->selects[i]);
        if (status != PQR_OK) return status;
        uint16_t defined = source->info->max_definition_level;
        size_t width = pqr_value_size(source->info->type);
        int64_t row = 0;
        while (row <= last) {
            size_t levels;
            status = read_batch(source, rows - row, &levels);
            if (status != PQR_OK) return status;
            if (!any_selected(q, row, levels)) { row += (int64_t)levels; continue; }
            const uint8_t *values = (const uint8_t *)&source->buffer;
            bool dense = source->batch.values == levels && source->info->type != PQR_BYTE_ARRAY && value_width(source->info->type) == width;
            if (dense && all_selected(q, row, levels)) {
                if (!out_append_block(&q->outputs[i], values, levels, width)) return fail(PQR_ERR_MEMORY, "out of memory for result", NULL);
                row += (int64_t)levels;
                continue;
            }
            size_t next = 0;
            for (size_t j = 0; j < levels; j++, row++) {
                const void *value = defined == 0 || source->definition[j] == defined ? values + next++ * width : NULL;
                if (selected(q, row) && !out_append(&q->outputs[i], value)) return fail(PQR_ERR_MEMORY, "out of memory for result", NULL);
            }
        }
    }
    return PQR_OK;
}

static bool groups_grow(query *q)
{
    size_t capacity = q->group_storage ? q->group_storage * 2u : 64u;
    size_t keys = capacity * q->group_count;
    size_t measures = capacity * q->measure_count;
    int64_t *group_keys = reserve(keys * sizeof(int64_t) + 1u);
    uint32_t *group_nulls = reserve(capacity * sizeof(uint32_t));
    double *measure_values = reserve(measures * sizeof(double) + 1u);
    int64_t *measure_counts = reserve(measures * sizeof(int64_t) + 1u);
    if (!group_keys || !group_nulls || !measure_values || !measure_counts) {
        release(group_keys, keys * sizeof(int64_t) + 1u);
        release(group_nulls, capacity * sizeof(uint32_t));
        release(measure_values, measures * sizeof(double) + 1u);
        release(measure_counts, measures * sizeof(int64_t) + 1u);
        return false;
    }
    size_t old_keys = q->group_storage * q->group_count;
    size_t old_measures = q->group_storage * q->measure_count;
    if (q->group_total) {
        memcpy(group_keys, q->group_keys, q->group_total * q->group_count * sizeof(int64_t));
        memcpy(group_nulls, q->group_nulls, q->group_total * sizeof(uint32_t));
        memcpy(measure_values, q->measure_values, q->group_total * q->measure_count * sizeof(double));
        memcpy(measure_counts, q->measure_counts, q->group_total * q->measure_count * sizeof(int64_t));
    }
    if (q->group_storage) {
        release(q->group_keys, old_keys * sizeof(int64_t) + 1u);
        release(q->group_nulls, q->group_storage * sizeof(uint32_t));
        release(q->measure_values, old_measures * sizeof(double) + 1u);
        release(q->measure_counts, old_measures * sizeof(int64_t) + 1u);
    }
    q->group_keys = group_keys;
    q->group_nulls = group_nulls;
    q->measure_values = measure_values;
    q->measure_counts = measure_counts;
    q->group_storage = capacity;
    return true;
}

static uint64_t group_hash(const int64_t *keys, uint32_t count, uint32_t nulls)
{
    uint64_t hash = hash_integer(nulls);
    for (uint32_t i = 0; i < count; i++) hash = hash_integer(hash ^ (uint64_t)keys[i]);
    return hash;
}

static bool slots_rebuild(query *q, size_t capacity)
{
    uint32_t *slots = reserve_zero(capacity * sizeof(uint32_t));
    if (!slots) return false;
    for (size_t g = 0; g < q->group_total; g++) {
        size_t index = (size_t)group_hash(q->group_keys + g * q->group_count, q->group_count, q->group_nulls[g]) & (capacity - 1u);
        while (slots[index]) index = (index + 1u) & (capacity - 1u);
        slots[index] = (uint32_t)g + 1u;
    }
    release(q->group_slots, q->group_capacity * sizeof(uint32_t));
    q->group_slots = slots;
    q->group_capacity = capacity;
    return true;
}

static int64_t group_find(query *q, const int64_t *keys, uint32_t nulls)
{
    if ((q->group_total + 1u) * 2u > q->group_capacity && !slots_rebuild(q, q->group_capacity ? q->group_capacity * 2u : 64u)) return -1;
    size_t mask = q->group_capacity - 1u;
    size_t index = (size_t)group_hash(keys, q->group_count, nulls) & mask;
    while (q->group_slots[index]) {
        size_t g = q->group_slots[index] - 1u;
        if (q->group_nulls[g] == nulls && memcmp(q->group_keys + g * q->group_count, keys, q->group_count * sizeof(int64_t)) == 0) return (int64_t)g;
        index = (index + 1u) & mask;
    }
    if (q->group_total == q->group_storage && !groups_grow(q)) return -1;
    size_t g = q->group_total++;
    if (q->group_count) memcpy(q->group_keys + g * q->group_count, keys, q->group_count * sizeof(int64_t));
    q->group_nulls[g] = nulls;
    for (uint32_t m = 0; m < q->measure_count; m++) {
        uint8_t op = q->measures[m].op;
        q->measure_values[g * q->measure_count + m] = op == MEASURE_MIN ? INFINITY : op == MEASURE_MAX ? -INFINITY : 0.0;
        q->measure_counts[g * q->measure_count + m] = 0;
    }
    q->group_slots[index] = (uint32_t)g + 1u;
    return (int64_t)g;
}

static double numeric(pqr_type type, bool unsigned_values, const void *value)
{
    switch (type) {
    case PQR_BOOLEAN: return *(const bool *)value ? 1.0 : 0.0;
    case PQR_INT32:
    case PQR_INT64: {
        int64_t whole = whole_value(type, unsigned_values, value);
        return beyond_signed(type, unsigned_values, whole) ? (double)(uint64_t)whole : (double)whole;
    }
    case PQR_FLOAT: return *(const float *)value;
    default: return *(const double *)value;
    }
}

static int64_t group_code(out_column *column, pqr_type type, const void *value)
{
    switch (type) {
    case PQR_BOOLEAN: return *(const bool *)value ? 1 : 0;
    case PQR_INT32: return *(const int32_t *)value;
    case PQR_INT64: return *(const int64_t *)value;
    case PQR_FLOAT: { double real = *(const float *)value; int64_t bits; memcpy(&bits, &real, 8); return bits; }
    case PQR_DOUBLE: { int64_t bits; memcpy(&bits, value, 8); return bits; }
    default: { const pqr_bytes *text = value; return strings_insert(&column->strings, text->data, text->length); }
    }
}

static int32_t cursor_for(query *q, uint32_t column)
{
    for (uint32_t i = 0; i < q->cursor_count; i++) if (q->cursors[i].active && q->cursors[i].index == column) return (int32_t)i;
    return -1;
}

static pqr_status aggregate_group(query *q, size_t group, int64_t rows)
{
    uint32_t wanted[MAX_GROUP_COLUMNS * 2u];
    uint32_t wanted_count = 0;
    for (uint32_t i = 0; i < q->group_count; i++) wanted[wanted_count++] = q->groups[i];
    for (uint32_t m = 0; m < q->measure_count; m++) {
        if (q->measures[m].column == NO_COLUMN) continue;
        bool seen = false;
        for (uint32_t i = 0; i < wanted_count; i++) seen = seen || wanted[i] == q->measures[m].column;
        if (!seen) wanted[wanted_count++] = q->measures[m].column;
    }
    for (uint32_t i = 0; i < q->cursor_count; i++) q->cursors[i].active = false;
    for (uint32_t i = 0; i < wanted_count; i++) {
        pqr_status status = cursor_open(&q->cursors[i], q->reader, group, wanted[i]);
        if (status != PQR_OK) return status;
    }
    int32_t group_cursor[MAX_GROUP_COLUMNS];
    for (uint32_t i = 0; i < q->group_count; i++) group_cursor[i] = cursor_for(q, q->groups[i]);
    int32_t measure_cursor[MAX_GROUP_COLUMNS * 2u];
    for (uint32_t m = 0; m < q->measure_count; m++) measure_cursor[m] = q->measures[m].column == NO_COLUMN ? -1 : cursor_for(q, q->measures[m].column);
    int64_t last = rows - 1;
    while (last >= 0 && !selected(q, last)) last--;
    const void *values[MAX_GROUP_COLUMNS * 2u];
    int64_t keys[MAX_GROUP_COLUMNS];
    for (int64_t row = 0; row <= last; row++) {
        for (uint32_t i = 0; i < wanted_count; i++) {
            pqr_status status = next_value(&q->cursors[i], &values[i]);
            if (status != PQR_OK) return status;
        }
        if (!selected(q, row)) continue;
        uint32_t nulls = 0;
        for (uint32_t i = 0; i < q->group_count; i++) {
            const void *value = values[group_cursor[i]];
            if (!value) { nulls |= 1u << i; keys[i] = 0; continue; }
            keys[i] = group_code(&q->outputs[i], q->cursors[group_cursor[i]].info->type, value);
            if (keys[i] < 0 && q->cursors[group_cursor[i]].info->type == PQR_BYTE_ARRAY) return fail(PQR_ERR_MEMORY, "out of memory for groups", NULL);
        }
        int64_t g = group_find(q, keys, nulls);
        if (g < 0) return fail(PQR_ERR_MEMORY, "out of memory for groups", NULL);
        for (uint32_t m = 0; m < q->measure_count; m++) {
            size_t slot = (size_t)g * q->measure_count + m;
            uint8_t op = q->measures[m].op;
            if (op == MEASURE_COUNT_ROWS) { q->measure_counts[slot]++; continue; }
            const void *value = values[measure_cursor[m]];
            if (!value) continue;
            q->measure_counts[slot]++;
            if (op == MEASURE_COUNT) continue;
            const cursor *source = &q->cursors[measure_cursor[m]];
            double number = numeric(source->info->type, source->unsigned_values, value);
            if (op == MEASURE_SUM) q->measure_values[slot] += number;
            else if (op == MEASURE_MIN && number < q->measure_values[slot]) q->measure_values[slot] = number;
            else if (op == MEASURE_MAX && number > q->measure_values[slot]) q->measure_values[slot] = number;
        }
    }
    return PQR_OK;
}

static pqr_status finish_aggregate(query *q)
{
    int64_t none[1] = {0};
    if (!q->group_count && !q->group_total && group_find(q, none, 0) < 0) return fail(PQR_ERR_MEMORY, "out of memory for groups", NULL);
    for (uint32_t i = 0; i < q->group_count; i++) {
        out_column *column = &q->outputs[i];
        string_table strings = column->strings;
        column->strings = (string_table){0};
        for (size_t g = 0; g < q->group_total; g++) if ((q->group_nulls[g] >> i) & 1u) column->nullable = true;
        for (size_t g = 0; g < q->group_total; g++) {
            bool missing = (q->group_nulls[g] >> i) & 1u;
            int64_t code = q->group_keys[g * q->group_count + i];
            if (missing) { if (!out_append(column, NULL)) return fail(PQR_ERR_MEMORY, "out of memory for result", NULL); continue; }
            bool ok;
            switch (column->type) {
            case PQR_BOOLEAN: { bool flag = code != 0; ok = out_append(column, &flag); break; }
            case PQR_INT32: { int32_t v = (int32_t)code; ok = out_append(column, &v); break; }
            case PQR_FLOAT: { double real; memcpy(&real, &code, 8); float v = (float)real; ok = out_append(column, &v); break; }
            case PQR_BYTE_ARRAY: { pqr_bytes text = { strings.arena.data + strings.offsets[code], strings.lengths[code] }; ok = out_append(column, &text); break; }
            default: ok = out_append(column, &code); break;
            }
            if (!ok) { strings_free(&strings); return fail(PQR_ERR_MEMORY, "out of memory for result", NULL); }
        }
        strings_free(&strings);
    }
    for (uint32_t m = 0; m < q->measure_count; m++) {
        out_column *column = &q->outputs[q->group_count + m];
        uint8_t op = q->measures[m].op;
        for (size_t g = 0; g < q->group_total; g++) {
            size_t slot = g * q->measure_count + m;
            bool counting = op == MEASURE_COUNT_ROWS || op == MEASURE_COUNT;
            double value = counting ? (double)q->measure_counts[slot] : q->measure_values[slot];
            if (!out_append(column, counting || q->measure_counts[slot] ? &value : NULL)) return fail(PQR_ERR_MEMORY, "out of memory for result", NULL);
        }
    }
    return PQR_OK;
}

static bool align_output(void)
{
    size_t padding = (8u - (output.length & 7u)) & 7u;
    return append_zero(&output, padding);
}

static bool write_block(const void *data, size_t length)
{
    uint32_t size = (uint32_t)length;
    return append(&output, &size, 4) && align_output() && (!length || append(&output, data, length));
}

static bool serialize(query *q)
{
    uint32_t magic = UINT32_C(0x31515150);
    uint32_t rows = q->output_count ? q->outputs[0].rows : 0;
    if (!append(&output, &magic, 4) || !append(&output, &rows, 4) || !append(&output, &q->output_count, 4)) return false;
    for (uint32_t i = 0; i < q->output_count; i++) {
        out_column *column = &q->outputs[i];
        uint8_t meta[8] = { column->type, column->logical, column->nullable ? 1 : 0, column->type == PQR_BYTE_ARRAY ? 1 : 0, column->unsigned_values ? 1 : 0, 0, 0, 0 };
        if (!append(&output, &column->name_length, 4) || !append(&output, column->name, column->name_length) || !append(&output, meta, 8)) return false;
    }
    for (uint32_t i = 0; i < q->output_count; i++) {
        out_column *column = &q->outputs[i];
        if (column->nullable && !write_block(column->valid.data, column->valid.length)) return false;
        if (!write_block(column->values.data, column->values.length)) return false;
        if (column->type == PQR_BYTE_ARRAY) {
            uint32_t count = (uint32_t)column->strings.count;
            buffer offsets = {0};
            bool ok = true;
            for (uint32_t s = 0; s <= count && ok; s++) {
                uint32_t offset = s < count ? column->strings.offsets[s] : (uint32_t)column->strings.arena.length;
                ok = append(&offsets, &offset, 4);
            }
            ok = ok && write_block(offsets.data, offsets.length) && write_block(column->strings.arena.data, column->strings.arena.length);
            buffer_free(&offsets);
            if (!ok) return false;
        }
    }
    return true;
}

static pqr_status host_read(void *context, uint64_t offset, uint8_t *data, size_t length)
{
    return pqq_host_read((uint32_t)(uintptr_t)context, (double)offset, data, (uint32_t)length) == 0 ? PQR_OK : PQR_ERR_IO;
}

static void query_free(query *q)
{
    for (uint32_t i = 0; i < q->filter_count; i++) {
        integers_free(&q->filters[i].integers);
        strings_free(&q->filters[i].texts);
    }
    release(q->filters, q->filter_count * sizeof(filter));
    for (uint32_t i = 0; i < q->output_count; i++) out_free(&q->outputs[i]);
    release(q->outputs, q->output_count * sizeof(out_column));
    for (uint32_t i = 0; i < q->cursor_count; i++) cursor_free(&q->cursors[i]);
    release(q->cursors, q->cursor_count * sizeof(cursor));
    release(q->columns, q->column_count * sizeof(uint32_t));
    release(q->selects, q->select_count * sizeof(uint32_t));
    release(q->groups, q->group_count * sizeof(uint32_t));
    release(q->measures, q->measure_count * sizeof(measure));
    release(q->selection, q->selection_bytes);
    release(q->group_slots, q->group_capacity * sizeof(uint32_t));
    if (q->group_storage) {
        release(q->group_keys, q->group_storage * q->group_count * sizeof(int64_t) + 1u);
        release(q->group_nulls, q->group_storage * sizeof(uint32_t));
        release(q->measure_values, q->group_storage * q->measure_count * sizeof(double) + 1u);
        release(q->measure_counts, q->group_storage * q->measure_count * sizeof(int64_t) + 1u);
    }
    release(q->reader_memory, q->reader_bytes);
    *q = (query){0};
}

static pqr_status parse_plan(query *q, plan_reader *plan)
{
    q->column_count = plan_u32(plan);
    if (!plan->ok || q->column_count > 4096u) return fail(PQR_ERR_ARGUMENT, "invalid plan", NULL);
    q->columns = reserve(q->column_count * sizeof(uint32_t));
    if (!q->columns) return fail(PQR_ERR_MEMORY, "out of memory for plan", NULL);
    for (uint32_t i = 0; i < q->column_count; i++) {
        pqr_bytes name = plan_text(plan);
        if (!plan->ok) return fail(PQR_ERR_ARGUMENT, "invalid plan", NULL);
        pqr_status status = resolve_column(q, name, &q->columns[i]);
        if (status != PQR_OK) return status;
    }
    uint32_t filter_count = plan_u32(plan);
    if (!plan->ok || filter_count > 256u) return fail(PQR_ERR_ARGUMENT, "invalid plan", NULL);
    q->filters = reserve_zero(filter_count * sizeof(filter));
    if (!q->filters) return fail(PQR_ERR_MEMORY, "out of memory for plan", NULL);
    q->filter_count = filter_count;
    for (uint32_t i = 0; i < filter_count; i++) {
        pqr_status status = parse_filter(q, plan, &q->filters[i]);
        if (status != PQR_OK) return status;
    }
    q->mode = plan_u8(plan);
    if (q->mode == MODE_SELECT) {
        uint32_t count = plan_u32(plan);
        bool every = count == UINT32_MAX;
        if (every) count = (uint32_t)pqr_column_count(q->reader);
        if (!plan->ok || count > 4096u) return fail(PQR_ERR_ARGUMENT, "invalid plan", NULL);
        q->selects = reserve(count * sizeof(uint32_t));
        if (!q->selects) return fail(PQR_ERR_MEMORY, "out of memory for plan", NULL);
        q->select_count = count;
        for (uint32_t i = 0; i < count; i++) {
            if (every) {
                pqr_status status = check_column(pqr_column_at(q->reader, i));
                if (status != PQR_OK) return status;
                q->selects[i] = i;
                continue;
            }
            pqr_status status = plan_column(q, plan, &q->selects[i]);
            if (status != PQR_OK) return status;
        }
        q->output_count = count;
    } else if (q->mode == MODE_AGGREGATE) {
        uint32_t groups = plan_u32(plan);
        if (!plan->ok || groups > MAX_GROUP_COLUMNS) return fail(PQR_ERR_ARGUMENT, "too many groups", NULL);
        q->groups = reserve(groups * sizeof(uint32_t));
        if (!q->groups) return fail(PQR_ERR_MEMORY, "out of memory for plan", NULL);
        q->group_count = groups;
        for (uint32_t i = 0; i < groups; i++) {
            pqr_status status = plan_column(q, plan, &q->groups[i]);
            if (status != PQR_OK) return status;
        }
        uint32_t measures = plan_u32(plan);
        if (!plan->ok || measures > MAX_GROUP_COLUMNS) return fail(PQR_ERR_ARGUMENT, "too many measures", NULL);
        q->measures = reserve_zero(measures * sizeof(measure));
        if (!q->measures) return fail(PQR_ERR_MEMORY, "out of memory for plan", NULL);
        q->measure_count = measures;
        for (uint32_t m = 0; m < measures; m++) {
            q->measures[m].op = plan_u8(plan);
            uint32_t reference = plan_u32(plan);
            q->measures[m].name = plan_text(plan);
            if (!plan->ok || q->measures[m].op < MEASURE_COUNT_ROWS || q->measures[m].op > MEASURE_MAX) return fail(PQR_ERR_ARGUMENT, "invalid measure", NULL);
            if (q->measures[m].op == MEASURE_COUNT_ROWS) { q->measures[m].column = NO_COLUMN; continue; }
            if (reference >= q->column_count) return fail(PQR_ERR_ARGUMENT, "invalid column reference", NULL);
            q->measures[m].column = q->columns[reference];
            pqr_type type = pqr_column_at(q->reader, q->measures[m].column)->type;
            if (q->measures[m].op != MEASURE_COUNT && type == PQR_BYTE_ARRAY) return fail(PQR_ERR_ARGUMENT, "numeric measure over text", NULL);
        }
        q->output_count = groups + measures;
    } else return fail(PQR_ERR_ARGUMENT, "unknown mode", NULL);
    if (plan->position != plan->length) return fail(PQR_ERR_ARGUMENT, "trailing bytes in plan", NULL);
    q->outputs = reserve_zero(q->output_count * sizeof(out_column));
    if (!q->outputs) return fail(PQR_ERR_MEMORY, "out of memory for result", NULL);
    for (uint32_t i = 0; i < q->output_count; i++) {
        out_column *column = &q->outputs[i];
        bool is_measure = q->mode == MODE_AGGREGATE && i >= q->group_count;
        if (is_measure) {
            const measure *m = &q->measures[i - q->group_count];
            column->name = (const char *)m->name.data;
            column->name_length = m->name.length;
            column->type = PQR_DOUBLE;
            column->nullable = m->op != MEASURE_COUNT_ROWS && m->op != MEASURE_COUNT;
            continue;
        }
        uint32_t index = q->mode == MODE_SELECT ? q->selects[i] : q->groups[i];
        const pqr_column_info *info = pqr_column_at(q->reader, index);
        column->name = info->node->name;
        column->name_length = (uint32_t)strlen(info->node->name);
        column->type = (uint8_t)info->type;
        column->logical = (uint8_t)info->node->logical.kind;
        column->nullable = info->max_definition_level > 0;
        column->unsigned_values = unsigned_column(info);
    }
    q->cursor_count = q->mode == MODE_AGGREGATE ? q->group_count + q->measure_count + 1u : 1u;
    q->cursors = reserve_zero(q->cursor_count * sizeof(cursor));
    if (!q->cursors) return fail(PQR_ERR_MEMORY, "out of memory for cursors", NULL);
    return PQR_OK;
}

static pqr_status run(query *q, const pqr_source *source, const uint8_t *plan_data, size_t plan_length)
{
    pqr_status status = pqr_memory_required(source, &q->reader_bytes);
    if (status != PQR_OK) return fail(status, "unreadable footer", NULL);
    q->reader_memory = reserve(q->reader_bytes);
    if (!q->reader_memory) return fail(PQR_ERR_MEMORY, "out of memory for footer", NULL);
    status = pqr_open(&q->reader, source, q->reader_memory, q->reader_bytes);
    if (status != PQR_OK) return fail(status, "invalid file", NULL);
    plan_reader plan = { plan_data, plan_length, 0, true };
    status = parse_plan(q, &plan);
    if (status != PQR_OK) return status;
    size_t groups = pqr_row_group_count(q->reader);
    stat_groups = (uint32_t)groups;
    for (size_t group = 0; group < groups; group++) {
        int64_t rows = pqr_row_group_at(q->reader, group)->num_rows;
        if (rows <= 0) continue;
        bool excluded = false;
        for (uint32_t i = 0; i < q->filter_count && !excluded; i++) excluded = filter_excludes_group(q, &q->filters[i], group);
        if (excluded) { stat_skipped++; continue; }
        size_t bytes = (size_t)((rows + 7) / 8);
        if (bytes > q->selection_bytes) {
            release(q->selection, q->selection_bytes);
            q->selection = reserve(bytes);
            q->selection_bytes = q->selection ? bytes : 0;
            if (!q->selection) return fail(PQR_ERR_MEMORY, "out of memory for selection", NULL);
        }
        int64_t count = 0;
        if (q->filter_count) {
            memset(q->selection, 0, bytes);
            for (uint32_t i = 0; i < q->filter_count; i++) {
                status = apply_filter(q, group, rows, &q->filters[i], i == 0, &count);
                if (status != PQR_OK) return fail(status, "filter failed", NULL);
                if (!count) break;
            }
        } else {
            memset(q->selection, 0xFF, bytes);
            count = rows;
        }
        stat_selected += (double)count;
        if (!count) continue;
        status = q->mode == MODE_SELECT ? select_group(q, group, rows) : aggregate_group(q, group, rows);
        if (status != PQR_OK) return last_error[0] ? status : fail(status, "column read failed", NULL);
    }
    if (q->mode == MODE_AGGREGATE) {
        status = finish_aggregate(q);
        if (status != PQR_OK) return status;
    }
    return serialize(q) ? PQR_OK : fail(PQR_ERR_MEMORY, "out of memory for output", NULL);
}

static int execute(const pqr_source *source, const uint8_t *plan, size_t plan_length)
{
    query q = {0};
    buffer_free(&output);
    last_error[0] = 0;
    stat_groups = stat_skipped = 0;
    stat_selected = 0;
    pqr_status status = run(&q, source, plan, plan_length);
    query_free(&q);
    if (status != PQR_OK) buffer_free(&output);
    return status;
}

int pqq_query_memory(const uint8_t *file, size_t bytes, const uint8_t *plan, size_t plan_length)
{
    pqr_source source = pqr_memory_source(file, bytes);
    return execute(&source, plan, plan_length);
}

int pqq_query_host(uint32_t handle, double size, const uint8_t *plan, size_t plan_length)
{
    pqr_source source = { .context = (void *)(uintptr_t)handle, .read = host_read, .map = NULL, .size = (uint64_t)size };
    return execute(&source, plan, plan_length);
}
