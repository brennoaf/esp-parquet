#include "pqr_internal.h"

#include <string.h>

#include "pqr_brotli_tables.h"

#define ROOT_BITS 8u
#define ROOT_ENTRIES (1u << ROOT_BITS)
#define MAX_CODE_LENGTH 15u
#define ENTRY_VALUE_MASK 0xFFFu
#define ENTRY_BITS_SHIFT 12u
#define ARENA_ENTRIES 65536u
#define MAX_TREES 256u
#define MAX_BLOCK_TYPES 256u
#define LITERAL_ALPHABET 256u
#define COMMAND_ALPHABET 704u
#define CODE_LENGTH_ALPHABET 18u
#define BLOCK_COUNT_ALPHABET 26u
#define MAX_DISTANCE_ALPHABET 544u
#define MAX_ALPHABET COMMAND_ALPHABET
#define LITERAL_CONTEXTS 64u
#define DISTANCE_CONTEXTS 4u
#define CATEGORIES 3u
#define CATEGORY_LITERAL 0u
#define CATEGORY_COMMAND 1u
#define CATEGORY_DISTANCE 2u
#define DICTIONARY_MIN_WORD 4u
#define DICTIONARY_MAX_WORD 24u
#define MAX_TRANSFORMED_WORD (DICTIONARY_MAX_WORD + 64u)
#define TRANSFORM_COUNT 121u
#define TRANSFORM_OMIT_LAST_MAX 9u
#define TRANSFORM_UPPERCASE_FIRST 10u
#define TRANSFORM_UPPERCASE_ALL 11u
#define TRANSFORM_OMIT_FIRST_BASE 11u
#define IMPLICIT_DISTANCE_SYMBOLS 128u
#define REFILL_THRESHOLD 32u

typedef struct {
    const uint8_t *next;
    const uint8_t *end;
    uint64_t accumulator;
    uint32_t bits;
    uint32_t missing_bytes;
} bit_reader;

typedef struct {
    uint32_t types;
    uint32_t type;
    uint32_t previous_type;
    uint32_t remaining;
    uint32_t type_tree;
    uint32_t count_tree;
} block_state;

typedef struct {
    uint16_t arena[ARENA_ENTRIES];
    uint32_t arena_used;
    uint8_t literal_map[LITERAL_CONTEXTS * MAX_BLOCK_TYPES];
    uint8_t distance_map[DISTANCE_CONTEXTS * MAX_BLOCK_TYPES];
    uint8_t context_modes[MAX_BLOCK_TYPES];
    uint32_t literal_trees[MAX_TREES];
    uint32_t distance_trees[MAX_TREES];
    uint32_t command_trees[MAX_BLOCK_TYPES];
    uint8_t lengths[MAX_ALPHABET];
    uint16_t sorted[MAX_ALPHABET];
    block_state blocks[CATEGORIES];
} workspace_state;

typedef struct {
    uint32_t base;
    uint8_t bits;
} length_code;

static const length_code insert_codes[24] = {
    {0, 0}, {1, 0}, {2, 0}, {3, 0}, {4, 0}, {5, 0}, {6, 1}, {8, 1}, {10, 2}, {14, 2}, {18, 3}, {26, 3},
    {34, 4}, {50, 4}, {66, 5}, {98, 5}, {130, 6}, {194, 7}, {322, 8}, {578, 9}, {1090, 10}, {2114, 12},
    {6210, 14}, {22594, 24},
};

static const length_code copy_codes[24] = {
    {2, 0}, {3, 0}, {4, 0}, {5, 0}, {6, 0}, {7, 0}, {8, 0}, {9, 0}, {10, 1}, {12, 1}, {14, 2}, {18, 2},
    {22, 3}, {30, 3}, {38, 4}, {54, 4}, {70, 5}, {102, 5}, {134, 6}, {198, 7}, {326, 8}, {582, 9},
    {1094, 10}, {2118, 24},
};

static const length_code block_codes[BLOCK_COUNT_ALPHABET] = {
    {1, 2}, {5, 2}, {9, 2}, {13, 2}, {17, 3}, {25, 3}, {33, 3}, {41, 3}, {49, 4}, {65, 4}, {81, 4}, {97, 4},
    {113, 5}, {145, 5}, {177, 5}, {209, 5}, {241, 6}, {305, 6}, {369, 7}, {497, 8}, {753, 9}, {1265, 10},
    {2289, 11}, {4337, 12}, {8433, 13}, {16625, 24},
};

static const uint8_t command_insert_base[11] = { 0, 0, 0, 0, 8, 8, 0, 16, 8, 16, 16 };
static const uint8_t command_copy_base[11] = { 0, 8, 0, 8, 0, 8, 16, 0, 16, 8, 16 };

static const uint8_t code_length_order[CODE_LENGTH_ALPHABET] = { 1, 2, 3, 4, 0, 5, 17, 6, 16, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
static const uint8_t code_length_prefix_bits[16] = { 2, 2, 2, 3, 2, 2, 2, 4, 2, 2, 2, 3, 2, 2, 2, 4 };
static const uint8_t code_length_prefix_value[16] = { 0, 4, 3, 2, 0, 4, 3, 1, 0, 4, 3, 2, 0, 4, 3, 5 };

static const uint8_t dictionary_size_bits[DICTIONARY_MAX_WORD + 1u] = {
    0, 0, 0, 0, 10, 10, 11, 11, 10, 10, 10, 10, 10, 9, 9, 8, 7, 7, 8, 7, 7, 6, 6, 5, 5,
};

static inline void refill(bit_reader *reader)
{
    while (reader->bits <= 56u) {
        uint64_t byte = 0;
        if (reader->next < reader->end) {
            byte = *reader->next++;
        } else {
            reader->missing_bytes++;
        }
        reader->accumulator |= byte << reader->bits;
        reader->bits += 8u;
    }
}

static inline uint32_t read_bits(bit_reader *reader, unsigned count)
{
    if (reader->bits < count) {
        refill(reader);
    }
    uint32_t value = (uint32_t)reader->accumulator & (uint32_t)(((uint64_t)1 << count) - 1u);
    reader->accumulator >>= count;
    reader->bits -= count;
    return value;
}

static bool reader_overran(const bit_reader *reader)
{
    return reader->missing_bytes * 8u > reader->bits;
}

static bool align_to_byte(bit_reader *reader)
{
    unsigned padding = reader->bits & 7u;
    return padding == 0 || read_bits(reader, padding) == 0;
}

static inline uint32_t read_symbol(bit_reader *reader, const uint16_t *table)
{
    if (reader->bits < REFILL_THRESHOLD) {
        refill(reader);
    }
    uint32_t window = (uint32_t)reader->accumulator;
    uint32_t entry = table[window & (ROOT_ENTRIES - 1u)];
    unsigned bits = entry >> ENTRY_BITS_SHIFT;
    if (bits > ROOT_BITS) {
        reader->accumulator >>= ROOT_BITS;
        reader->bits -= ROOT_BITS;
        window >>= ROOT_BITS;
        entry = table[(entry & ENTRY_VALUE_MASK) + (window & ((1u << (bits - ROOT_BITS)) - 1u))];
        bits = entry >> ENTRY_BITS_SHIFT;
    }
    reader->accumulator >>= bits;
    reader->bits -= bits;
    return entry & ENTRY_VALUE_MASK;
}

static pqr_status arena_take(workspace_state *state, uint32_t entries, uint32_t *start)
{
    if (entries > ARENA_ENTRIES - state->arena_used) {
        return PQR_ERR_MEMORY;
    }
    *start = state->arena_used;
    state->arena_used += entries;
    return PQR_OK;
}

static inline uint32_t next_reversed_code(uint32_t code, unsigned length)
{
    uint32_t step = 1u << (length - 1u);
    while (code & step) {
        step >>= 1;
    }
    return step ? (code & (step - 1u)) + step : 0u;
}

static pqr_status build_table(workspace_state *state, uint32_t alphabet, uint32_t *tree)
{
    uint16_t counts[MAX_CODE_LENGTH + 1u] = { 0 };
    uint16_t offsets[MAX_CODE_LENGTH + 2u];
    uint32_t used = 0;
    uint32_t single = 0;
    for (uint32_t symbol = 0; symbol < alphabet; symbol++) {
        unsigned length = state->lengths[symbol];
        if (length) {
            counts[length]++;
            used++;
            single = symbol;
        }
    }
    uint32_t start = 0;
    pqr_status status = arena_take(state, ROOT_ENTRIES, &start);
    if (status != PQR_OK) {
        return status;
    }
    *tree = start;
    uint16_t *table = state->arena + start;
    if (used <= 1u) {
        for (uint32_t i = 0; i < ROOT_ENTRIES; i++) {
            table[i] = (uint16_t)single;
        }
        return PQR_OK;
    }
    offsets[1] = 0;
    for (unsigned length = 1; length <= MAX_CODE_LENGTH; length++) {
        offsets[length + 1u] = (uint16_t)(offsets[length] + counts[length]);
    }
    for (uint32_t symbol = 0; symbol < alphabet; symbol++) {
        unsigned length = state->lengths[symbol];
        if (length) {
            state->sorted[offsets[length]++] = (uint16_t)symbol;
        }
    }
    uint32_t code = 0;
    uint32_t index = 0;
    uint32_t current_root = UINT32_MAX;
    uint32_t sub_start = 0;
    uint32_t sub_bits = 0;
    for (unsigned length = 1; length <= MAX_CODE_LENGTH; length++) {
        for (uint32_t remaining = counts[length]; remaining > 0; remaining--) {
            uint32_t symbol = state->sorted[index++];
            if (length <= ROOT_BITS) {
                uint16_t entry = (uint16_t)((length << ENTRY_BITS_SHIFT) | symbol);
                for (uint32_t slot = code; slot < ROOT_ENTRIES; slot += 1u << length) {
                    table[slot] = entry;
                }
            } else {
                uint32_t root = code & (ROOT_ENTRIES - 1u);
                if (root != current_root) {
                    current_root = root;
                    sub_bits = length - ROOT_BITS;
                    int32_t left = (int32_t)(remaining) - (int32_t)(1u << sub_bits);
                    for (unsigned longer = length + 1u; left < 0 && longer <= MAX_CODE_LENGTH; longer++) {
                        sub_bits++;
                        left = left * 2 + (int32_t)counts[longer];
                    }
                    status = arena_take(state, 1u << sub_bits, &sub_start);
                    if (status != PQR_OK) {
                        return status;
                    }
                    uint32_t relative = sub_start - start;
                    if (relative > ENTRY_VALUE_MASK) {
                        return PQR_ERR_FORMAT;
                    }
                    table[root] = (uint16_t)(((sub_bits + ROOT_BITS) << ENTRY_BITS_SHIFT) | relative);
                }
                unsigned extra = length - ROOT_BITS;
                uint16_t entry = (uint16_t)((extra << ENTRY_BITS_SHIFT) | symbol);
                for (uint32_t slot = code >> ROOT_BITS; slot < (1u << sub_bits); slot += 1u << extra) {
                    state->arena[sub_start + slot] = entry;
                }
            }
            code = next_reversed_code(code, length);
        }
    }
    return PQR_OK;
}

static unsigned alphabet_bit_width(uint32_t alphabet)
{
    unsigned bits = 0;
    for (uint32_t value = alphabet - 1u; value; value >>= 1) {
        bits++;
    }
    return bits;
}

static pqr_status read_simple_code(workspace_state *state, bit_reader *reader, uint32_t alphabet, uint32_t *tree)
{
    uint32_t count = read_bits(reader, 2) + 1u;
    unsigned width = alphabet_bit_width(alphabet);
    uint32_t symbols[4];
    for (uint32_t i = 0; i < count; i++) {
        symbols[i] = read_bits(reader, width);
        if (symbols[i] >= alphabet) {
            return PQR_ERR_FORMAT;
        }
        for (uint32_t j = 0; j < i; j++) {
            if (symbols[j] == symbols[i]) {
                return PQR_ERR_FORMAT;
            }
        }
    }
    memset(state->lengths, 0, alphabet);
    switch (count) {
    case 1:
        state->lengths[symbols[0]] = 1;
        break;
    case 2:
        state->lengths[symbols[0]] = 1;
        state->lengths[symbols[1]] = 1;
        break;
    case 3:
        state->lengths[symbols[0]] = 1;
        state->lengths[symbols[1]] = 2;
        state->lengths[symbols[2]] = 2;
        break;
    default:
        if (read_bits(reader, 1)) {
            state->lengths[symbols[0]] = 1;
            state->lengths[symbols[1]] = 2;
            state->lengths[symbols[2]] = 3;
            state->lengths[symbols[3]] = 3;
        } else {
            for (uint32_t i = 0; i < 4; i++) {
                state->lengths[symbols[i]] = 2;
            }
        }
        break;
    }
    return build_table(state, alphabet, tree);
}

static pqr_status read_complex_code(workspace_state *state, bit_reader *reader, uint32_t alphabet, uint32_t skip, uint32_t *tree)
{
    uint8_t code_lengths[CODE_LENGTH_ALPHABET] = { 0 };
    int32_t space = 32;
    uint32_t nonzero = 0;
    for (uint32_t i = skip; i < CODE_LENGTH_ALPHABET && space > 0; i++) {
        if (reader->bits < 4u) {
            refill(reader);
        }
        uint32_t peek = (uint32_t)reader->accumulator & 15u;
        unsigned bits = code_length_prefix_bits[peek];
        uint32_t value = code_length_prefix_value[peek];
        reader->accumulator >>= bits;
        reader->bits -= bits;
        code_lengths[code_length_order[i]] = (uint8_t)value;
        if (value) {
            space -= (int32_t)(32u >> value);
            nonzero++;
        }
    }
    if (nonzero != 1u && space != 0) {
        return PQR_ERR_FORMAT;
    }
    memset(state->lengths, 0, CODE_LENGTH_ALPHABET);
    memcpy(state->lengths, code_lengths, CODE_LENGTH_ALPHABET);
    uint32_t saved_arena = state->arena_used;
    uint32_t code_tree = 0;
    pqr_status status = build_table(state, CODE_LENGTH_ALPHABET, &code_tree);
    if (status != PQR_OK) {
        return status;
    }
    uint16_t code_table[ROOT_ENTRIES];
    memcpy(code_table, state->arena + code_tree, sizeof(code_table));
    state->arena_used = saved_arena;

    memset(state->lengths, 0, alphabet);
    int32_t remaining = 32768;
    uint32_t symbol = 0;
    unsigned previous = 8;
    uint32_t repeat = 0;
    unsigned repeat_length = 0;
    while (symbol < alphabet && remaining > 0) {
        uint32_t code = read_symbol(reader, code_table);
        if (code < 16u) {
            repeat = 0;
            state->lengths[symbol++] = (uint8_t)code;
            if (code) {
                previous = code;
                remaining -= (int32_t)(32768u >> code);
            }
            continue;
        }
        unsigned extra_bits = code - 14u;
        unsigned new_length = code == 16u ? previous : 0u;
        if (repeat_length != new_length) {
            repeat = 0;
            repeat_length = new_length;
        }
        uint32_t old_repeat = repeat;
        if (repeat > 0) {
            repeat = (repeat - 2u) << extra_bits;
        }
        repeat += read_bits(reader, extra_bits) + 3u;
        uint32_t delta = repeat - old_repeat;
        if (delta > alphabet - symbol) {
            return PQR_ERR_FORMAT;
        }
        if (new_length) {
            memset(state->lengths + symbol, (int)new_length, delta);
            remaining -= (int32_t)(delta << (15u - new_length));
        }
        symbol += delta;
    }
    if (remaining != 0) {
        return PQR_ERR_FORMAT;
    }
    return build_table(state, alphabet, tree);
}

static pqr_status read_prefix_code(workspace_state *state, bit_reader *reader, uint32_t alphabet, uint32_t *tree)
{
    uint32_t kind = read_bits(reader, 2);
    return kind == 1u ? read_simple_code(state, reader, alphabet, tree) : read_complex_code(state, reader, alphabet, kind, tree);
}

static uint32_t read_counter(bit_reader *reader)
{
    if (!read_bits(reader, 1)) {
        return 1;
    }
    unsigned width = read_bits(reader, 3);
    return width == 0 ? 2u : (1u << width) + 1u + read_bits(reader, width);
}

static uint32_t read_length_code(bit_reader *reader, const length_code *table, uint32_t code)
{
    return table[code].base + read_bits(reader, table[code].bits);
}

static pqr_status read_block_category(workspace_state *state, bit_reader *reader, block_state *block)
{
    *block = (block_state){ .types = read_counter(reader), .previous_type = 1u, .remaining = UINT32_MAX };
    if (block->types < 2u) {
        return PQR_OK;
    }
    pqr_status status = read_prefix_code(state, reader, block->types + 2u, &block->type_tree);
    if (status == PQR_OK) {
        status = read_prefix_code(state, reader, BLOCK_COUNT_ALPHABET, &block->count_tree);
    }
    if (status == PQR_OK) {
        uint32_t code = read_symbol(reader, state->arena + block->count_tree);
        block->remaining = read_length_code(reader, block_codes, code);
    }
    return status;
}

static inline void switch_block(const workspace_state *state, bit_reader *reader, block_state *block)
{
    uint32_t code = read_symbol(reader, state->arena + block->type_tree);
    uint32_t next = code == 0u ? block->previous_type : code == 1u ? block->type + 1u : code - 2u;
    if (next >= block->types) {
        next -= block->types;
    }
    block->previous_type = block->type;
    block->type = next;
    uint32_t count = read_symbol(reader, state->arena + block->count_tree);
    block->remaining = read_length_code(reader, block_codes, count);
}

static pqr_status read_context_map(workspace_state *state, bit_reader *reader, uint32_t trees, uint8_t *map, uint32_t size)
{
    uint32_t run_max = 0;
    if (read_bits(reader, 1)) {
        run_max = read_bits(reader, 4) + 1u;
    }
    uint32_t saved_arena = state->arena_used;
    uint32_t tree = 0;
    pqr_status status = read_prefix_code(state, reader, trees + run_max, &tree);
    if (status != PQR_OK) {
        return status;
    }
    for (uint32_t i = 0; i < size;) {
        uint32_t code = read_symbol(reader, state->arena + tree);
        if (code == 0u) {
            map[i++] = 0;
        } else if (code <= run_max) {
            uint32_t run = (1u << code) + read_bits(reader, code);
            if (run > size - i) {
                return PQR_ERR_FORMAT;
            }
            memset(map + i, 0, run);
            i += run;
        } else {
            map[i++] = (uint8_t)(code - run_max);
        }
    }
    if (read_bits(reader, 1)) {
        uint8_t order[MAX_TREES];
        for (uint32_t i = 0; i < MAX_TREES; i++) {
            order[i] = (uint8_t)i;
        }
        for (uint32_t i = 0; i < size; i++) {
            uint32_t index = map[i];
            uint8_t value = order[index];
            map[i] = value;
            memmove(order + 1, order, index);
            order[0] = value;
        }
    }
    state->arena_used = saved_arena;
    return PQR_OK;
}

static inline void uppercase_at(uint8_t *word, uint32_t *position, uint32_t length)
{
    uint32_t at = *position;
    if (word[at] < 0xC0u) {
        if (word[at] >= 'a' && word[at] <= 'z') {
            word[at] ^= 32u;
        }
        *position = at + 1u;
    } else if (word[at] < 0xE0u) {
        if (at + 1u < length) {
            word[at + 1u] ^= 32u;
        }
        *position = at + 2u;
    } else {
        if (at + 2u < length) {
            word[at + 2u] ^= 5u;
        }
        *position = at + 3u;
    }
}

static uint32_t transform_word(uint8_t *out, const uint8_t *word, uint32_t length, uint32_t transform)
{
    const uint8_t *entry = pqr_brotli_transforms + transform * 3u;
    const uint8_t *prefix = pqr_brotli_prefix_suffix + pqr_brotli_prefix_offsets[entry[0]];
    const uint8_t *suffix = pqr_brotli_prefix_suffix + pqr_brotli_prefix_offsets[entry[2]];
    uint32_t type = entry[1];
    uint32_t written = prefix[0];
    memcpy(out, prefix + 1, written);
    uint32_t skip = 0;
    uint32_t keep = length;
    if (type >= 1u && type <= TRANSFORM_OMIT_LAST_MAX) {
        keep = type < length ? length - type : 0u;
    } else if (type > TRANSFORM_OMIT_FIRST_BASE) {
        skip = type - TRANSFORM_OMIT_FIRST_BASE;
        if (skip > length) {
            skip = length;
        }
        keep = length - skip;
    }
    memcpy(out + written, word + skip, keep);
    if (type == TRANSFORM_UPPERCASE_FIRST && keep > 0) {
        uint32_t position = written;
        uppercase_at(out, &position, written + keep);
    } else if (type == TRANSFORM_UPPERCASE_ALL) {
        uint32_t position = written;
        while (position < written + keep) {
            uppercase_at(out, &position, written + keep);
        }
    }
    written += keep;
    memcpy(out + written, suffix + 1, suffix[0]);
    return written + suffix[0];
}

static uint32_t dictionary_offset(uint32_t length)
{
    uint32_t offset = 0;
    for (uint32_t size = DICTIONARY_MIN_WORD; size < length; size++) {
        offset += size << dictionary_size_bits[size];
    }
    return offset;
}

static pqr_status copy_dictionary_word(uint8_t *output, size_t output_length, size_t *position, uint32_t *meta_remaining,
                                       uint32_t copy_length, uint32_t word_id)
{
    if (copy_length < DICTIONARY_MIN_WORD || copy_length > DICTIONARY_MAX_WORD) {
        return PQR_ERR_FORMAT;
    }
    unsigned bits = dictionary_size_bits[copy_length];
    uint32_t index = word_id & ((1u << bits) - 1u);
    uint32_t transform = word_id >> bits;
    if (transform >= TRANSFORM_COUNT) {
        return PQR_ERR_FORMAT;
    }
    const uint8_t *word = pqr_brotli_dictionary + dictionary_offset(copy_length) + (size_t)index * copy_length;
    uint8_t buffer[MAX_TRANSFORMED_WORD];
    uint32_t written = transform_word(buffer, word, copy_length, transform);
    if (written > *meta_remaining || written > output_length - *position) {
        return PQR_ERR_FORMAT;
    }
    memcpy(output + *position, buffer, written);
    *position += written;
    *meta_remaining -= written;
    return PQR_OK;
}

static inline uint32_t short_distance(uint32_t code, const uint32_t *ring, uint32_t ring_index)
{
    static const uint8_t ring_back[16] = { 0, 1, 2, 3, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1 };
    static const int8_t adjustment[16] = { 0, 0, 0, 0, -1, 1, -2, 2, -3, 3, -1, 1, -2, 2, -3, 3 };
    return (uint32_t)((int32_t)ring[(ring_index - 1u - ring_back[code]) & 3u] + adjustment[code]);
}

static pqr_status read_meta_block_trees(workspace_state *state, bit_reader *reader, uint32_t *postfix, uint32_t *direct,
                                        uint32_t *literal_tree_count, uint32_t *distance_tree_count)
{
    state->arena_used = 0;
    for (uint32_t category = 0; category < CATEGORIES; category++) {
        pqr_status status = read_block_category(state, reader, &state->blocks[category]);
        if (status != PQR_OK) {
            return status;
        }
    }
    *postfix = read_bits(reader, 2);
    *direct = read_bits(reader, 4) << *postfix;
    uint32_t literal_types = state->blocks[CATEGORY_LITERAL].types;
    uint32_t command_types = state->blocks[CATEGORY_COMMAND].types;
    uint32_t distance_types = state->blocks[CATEGORY_DISTANCE].types;
    for (uint32_t i = 0; i < literal_types; i++) {
        state->context_modes[i] = (uint8_t)read_bits(reader, 2);
    }
    *literal_tree_count = read_counter(reader);
    uint32_t literal_map_size = LITERAL_CONTEXTS * literal_types;
    pqr_status status = PQR_OK;
    if (*literal_tree_count >= 2u) {
        status = read_context_map(state, reader, *literal_tree_count, state->literal_map, literal_map_size);
    } else {
        memset(state->literal_map, 0, literal_map_size);
    }
    if (status != PQR_OK) {
        return status;
    }
    *distance_tree_count = read_counter(reader);
    uint32_t distance_map_size = DISTANCE_CONTEXTS * distance_types;
    if (*distance_tree_count >= 2u) {
        status = read_context_map(state, reader, *distance_tree_count, state->distance_map, distance_map_size);
    } else {
        memset(state->distance_map, 0, distance_map_size);
    }
    if (status != PQR_OK) {
        return status;
    }
    for (uint32_t i = 0; i < *literal_tree_count && status == PQR_OK; i++) {
        status = read_prefix_code(state, reader, LITERAL_ALPHABET, &state->literal_trees[i]);
    }
    for (uint32_t i = 0; i < command_types && status == PQR_OK; i++) {
        status = read_prefix_code(state, reader, COMMAND_ALPHABET, &state->command_trees[i]);
    }
    uint32_t distance_alphabet = 16u + *direct + (48u << *postfix);
    if (distance_alphabet > MAX_DISTANCE_ALPHABET) {
        return PQR_ERR_FORMAT;
    }
    for (uint32_t i = 0; i < *distance_tree_count && status == PQR_OK; i++) {
        status = read_prefix_code(state, reader, distance_alphabet, &state->distance_trees[i]);
    }
    return status;
}

static pqr_status decode_compressed(workspace_state *state, bit_reader *reader, uint8_t *output, size_t output_length,
                                    size_t *position_io, uint32_t meta_length, size_t window, uint32_t *ring, uint32_t *ring_index)
{
    uint32_t postfix = 0;
    uint32_t direct = 0;
    uint32_t literal_tree_count = 0;
    uint32_t distance_tree_count = 0;
    pqr_status status = read_meta_block_trees(state, reader, &postfix, &direct, &literal_tree_count, &distance_tree_count);
    if (status != PQR_OK) {
        return status;
    }
    block_state *literal_block = &state->blocks[CATEGORY_LITERAL];
    block_state *command_block = &state->blocks[CATEGORY_COMMAND];
    block_state *distance_block = &state->blocks[CATEGORY_DISTANCE];
    size_t position = *position_io;
    uint32_t postfix_mask = (1u << postfix) - 1u;
    uint32_t remaining = meta_length;
    while (remaining > 0) {
        if (command_block->remaining == 0) {
            switch_block(state, reader, command_block);
        }
        command_block->remaining--;
        uint32_t symbol = read_symbol(reader, state->arena + state->command_trees[command_block->type]);
        uint32_t cell = symbol >> 6;
        uint32_t insert_code = command_insert_base[cell] + ((symbol >> 3) & 7u);
        uint32_t copy_code = command_copy_base[cell] + (symbol & 7u);
        uint32_t insert_length = read_length_code(reader, insert_codes, insert_code);
        uint32_t copy_length = read_length_code(reader, copy_codes, copy_code);
        if (insert_length > remaining || insert_length > output_length - position) {
            return PQR_ERR_FORMAT;
        }
        for (uint32_t i = 0; i < insert_length; i++) {
            if (literal_block->remaining == 0) {
                switch_block(state, reader, literal_block);
            }
            literal_block->remaining--;
            uint32_t p1 = position >= 1u ? output[position - 1u] : 0u;
            uint32_t p2 = position >= 2u ? output[position - 2u] : 0u;
            const uint8_t *lookup = pqr_brotli_context_lookup + ((size_t)state->context_modes[literal_block->type] << 9);
            uint32_t context = (uint32_t)lookup[p1] | lookup[256u + p2];
            uint32_t tree = state->literal_map[literal_block->type * LITERAL_CONTEXTS + context];
            if (tree >= literal_tree_count) {
                return PQR_ERR_FORMAT;
            }
            output[position++] = (uint8_t)read_symbol(reader, state->arena + state->literal_trees[tree]);
        }
        remaining -= insert_length;
        if (remaining == 0) {
            break;
        }
        uint32_t distance_code = 0;
        if (symbol >= IMPLICIT_DISTANCE_SYMBOLS) {
            if (distance_block->remaining == 0) {
                switch_block(state, reader, distance_block);
            }
            distance_block->remaining--;
            uint32_t context = copy_length > 4u ? 3u : copy_length - 2u;
            uint32_t tree = state->distance_map[distance_block->type * DISTANCE_CONTEXTS + context];
            if (tree >= distance_tree_count) {
                return PQR_ERR_FORMAT;
            }
            distance_code = read_symbol(reader, state->arena + state->distance_trees[tree]);
        }
        uint32_t distance;
        if (distance_code < 16u) {
            distance = short_distance(distance_code, ring, *ring_index);
        } else if (distance_code < 16u + direct) {
            distance = distance_code - 15u;
        } else {
            uint32_t code = distance_code - direct - 16u;
            unsigned extra_bits = 1u + (code >> (postfix + 1u));
            uint32_t high = code >> postfix;
            uint32_t low = code & postfix_mask;
            uint32_t extra = read_bits(reader, extra_bits);
            uint64_t base = ((uint64_t)(2u + (high & 1u)) << extra_bits) - 4u;
            uint64_t wide = ((base + extra) << postfix) + low + direct + 1u;
            if (wide > INT32_MAX) {
                return PQR_ERR_FORMAT;
            }
            distance = (uint32_t)wide;
        }
        if ((int32_t)distance <= 0) {
            return PQR_ERR_FORMAT;
        }
        size_t max_distance = position < window ? position : window;
        if (distance > max_distance) {
            status = copy_dictionary_word(output, output_length, &position, &remaining, copy_length, distance - (uint32_t)max_distance - 1u);
            if (status != PQR_OK) {
                return status;
            }
            continue;
        }
        if (copy_length > remaining || copy_length > output_length - position) {
            return PQR_ERR_FORMAT;
        }
        const uint8_t *source = output + position - distance;
        uint8_t *target = output + position;
        if (distance >= copy_length) {
            memcpy(target, source, copy_length);
        } else {
            for (uint32_t i = 0; i < copy_length; i++) {
                target[i] = source[i];
            }
        }
        position += copy_length;
        remaining -= copy_length;
        if (distance_code != 0u) {
            ring[*ring_index & 3u] = distance;
            *ring_index += 1u;
        }
        if (reader_overran(reader)) {
            return PQR_ERR_FORMAT;
        }
    }
    *position_io = position;
    return reader_overran(reader) ? PQR_ERR_FORMAT : PQR_OK;
}

static pqr_status skip_metadata(bit_reader *reader)
{
    if (read_bits(reader, 1)) {
        return PQR_ERR_FORMAT;
    }
    uint32_t skip_bytes = read_bits(reader, 2);
    uint32_t skip_length = 0;
    for (uint32_t i = 0; i < skip_bytes; i++) {
        uint32_t byte = read_bits(reader, 8);
        if (i + 1u == skip_bytes && skip_bytes > 1u && byte == 0u) {
            return PQR_ERR_FORMAT;
        }
        skip_length |= byte << (i * 8u);
    }
    if (skip_bytes > 0) {
        skip_length++;
    }
    if (!align_to_byte(reader)) {
        return PQR_ERR_FORMAT;
    }
    for (uint32_t i = 0; i < skip_length; i++) {
        read_bits(reader, 8);
        if (reader_overran(reader)) {
            return PQR_ERR_FORMAT;
        }
    }
    return PQR_OK;
}

static pqr_status copy_uncompressed(bit_reader *reader, uint8_t *output, size_t output_length, size_t *position, uint32_t length)
{
    if (!align_to_byte(reader) || length > output_length - *position) {
        return PQR_ERR_FORMAT;
    }
    uint8_t *target = output + *position;
    uint32_t done = 0;
    while (done < length && reader->bits >= 8u) {
        target[done++] = (uint8_t)read_bits(reader, 8);
    }
    if (length - done > (size_t)(reader->end - reader->next)) {
        return PQR_ERR_FORMAT;
    }
    if (reader_overran(reader)) {
        return PQR_ERR_FORMAT;
    }
    memcpy(target + done, reader->next, length - done);
    reader->next += length - done;
    *position += length;
    return PQR_OK;
}

static unsigned read_window_bits(bit_reader *reader)
{
    if (!read_bits(reader, 1)) {
        return 16;
    }
    unsigned low = read_bits(reader, 3);
    if (low != 0) {
        return 17u + low;
    }
    unsigned high = read_bits(reader, 3);
    if (high == 0) {
        return 17;
    }
    return high == 1u ? 0u : 8u + high;
}

size_t pqr_brotli_workspace(void)
{
    return sizeof(workspace_state);
}

pqr_status pqr_brotli_decompress(const uint8_t *input, size_t input_length, uint8_t *output, size_t output_length, void *workspace)
{
    if (!workspace) {
        return PQR_ERR_ARGUMENT;
    }
    workspace_state *state = workspace;
    bit_reader reader = { input, input + input_length, 0, 0, 0 };
    unsigned window_bits = read_window_bits(&reader);
    if (window_bits == 0) {
        return PQR_ERR_FORMAT;
    }
    size_t window = ((size_t)1 << window_bits) - 16u;
    uint32_t ring[4] = { 16, 15, 11, 4 };
    uint32_t ring_index = 4;
    size_t position = 0;
    for (;;) {
        uint32_t last = read_bits(&reader, 1);
        if (last && read_bits(&reader, 1)) {
            break;
        }
        uint32_t nibbles = read_bits(&reader, 2);
        if (nibbles == 3u) {
            if (last) {
                return PQR_ERR_FORMAT;
            }
            pqr_status status = skip_metadata(&reader);
            if (status != PQR_OK) {
                return status;
            }
            continue;
        }
        nibbles += 4u;
        uint32_t length = 0;
        for (uint32_t i = 0; i < nibbles; i++) {
            uint32_t nibble = read_bits(&reader, 4);
            if (i + 1u == nibbles && nibbles > 4u && nibble == 0u) {
                return PQR_ERR_FORMAT;
            }
            length |= nibble << (i * 4u);
        }
        length += 1u;
        bool uncompressed = !last && read_bits(&reader, 1) != 0u;
        pqr_status status = uncompressed
            ? copy_uncompressed(&reader, output, output_length, &position, length)
            : decode_compressed(state, &reader, output, output_length, &position, length, window, ring, &ring_index);
        if (status != PQR_OK) {
            return status;
        }
        if (reader_overran(&reader)) {
            return PQR_ERR_FORMAT;
        }
        if (last) {
            break;
        }
    }
    return position == output_length ? PQR_OK : PQR_ERR_FORMAT;
}
