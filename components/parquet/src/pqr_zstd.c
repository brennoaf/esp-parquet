#include <string.h>

#include "pqr_internal.h"

#define ZSTD_MAGIC 0xFD2FB528u
#define SKIPPABLE_MAGIC 0x184D2A50u
#define SKIPPABLE_MASK 0xFFFFFFF0u
#define MAX_BLOCK_SIZE 131072u
#define FSE_MAX_LOG 9u
#define FSE_MAX_SYMBOLS 64u
#define HUF_MAX_LOG 11u
#define HUF_MAX_SYMBOLS 256u
#define WEIGHTS_MAX_LOG 6u
#define LL_MAX_SYMBOL 35u
#define ML_MAX_SYMBOL 52u
#define OF_MAX_SYMBOL 31u
#define LL_MAX_LOG 9u
#define ML_MAX_LOG 9u
#define OF_MAX_LOG 8u

typedef struct {
    uint8_t symbol;
    uint8_t bits;
    uint16_t next;
} fse_entry;

typedef struct {
    fse_entry entries[1u << FSE_MAX_LOG];
    unsigned log;
    bool valid;
} fse_table;

typedef struct {
    uint8_t symbol;
    uint8_t bits;
} huf_entry;

typedef struct {
    fse_table literal_lengths;
    fse_table match_lengths;
    fse_table offsets;
    fse_table weights_table;
    huf_entry huffman[1u << HUF_MAX_LOG];
    unsigned huffman_log;
    bool huffman_valid;
    int16_t norm[FSE_MAX_SYMBOLS];
    uint8_t weights[HUF_MAX_SYMBOLS];
    uint32_t repeat[3];
} zstd_workspace;

typedef struct {
    const uint8_t *data;
    int32_t left;
} back_bits;

typedef struct {
    const uint8_t *data;
    size_t size;
    size_t bit;
} forward_bits;

static const uint32_t ll_base[36] = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 18, 20, 22, 24, 28, 32, 40,
    48, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768, 65536,
};
static const uint8_t ll_bits[36] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 3, 3,
    4, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
};
static const uint32_t ml_base[53] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32,
    33, 34, 35, 37, 39, 41, 43, 47, 51, 59, 67, 83, 99, 131, 259, 515, 1027, 2051, 4099, 8195, 16387, 32771, 65539,
};
static const uint8_t ml_bits[53] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 1, 1, 1, 1, 2, 2, 3, 3, 4, 4, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
};
static const int16_t ll_default[36] = {
    4, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 3, 2, 1, 1, 1, 1, 1, -1, -1, -1, -1,
};
static const int16_t ml_default[53] = {
    1, 4, 3, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1, -1, -1,
};
static const int16_t of_default[29] = {
    1, 1, 1, 1, 1, 1, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1,
};

static unsigned highbit(uint32_t value)
{
    return 31u - (unsigned)__builtin_clz(value);
}

static uint32_t forward_peek(const forward_bits *bits, unsigned count)
{
    size_t byte = bits->bit >> 3;
    uint32_t value = 0;
    for (unsigned i = 0; i < 4; i++) {
        if (byte + i < bits->size) value |= (uint32_t)bits->data[byte + i] << (8 * i);
    }
    return (value >> (bits->bit & 7u)) & ((1u << count) - 1u);
}

static pqr_status back_init(back_bits *bits, const uint8_t *data, size_t size)
{
    if (size == 0 || size > MAX_BLOCK_SIZE || data[size - 1] == 0) {
        return PQR_ERR_FORMAT;
    }
    bits->data = data;
    bits->left = (int32_t)(size * 8 - 8 + highbit(data[size - 1]));
    return PQR_OK;
}

static uint32_t back_peek(const back_bits *bits, unsigned count)
{
    if (count == 0) {
        return 0;
    }
    int32_t position = bits->left - (int32_t)count;
    if (position >= 0 && count <= 25) {
        return (pqr_load32(bits->data + (position >> 3)) >> (position & 7)) & ((1u << count) - 1u);
    }
    uint64_t mask = ((uint64_t)1 << count) - 1u;
    if (position >= 0) {
        return (uint32_t)((pqr_load64(bits->data + (position >> 3)) >> (position & 7)) & mask);
    }
    if (position + (int32_t)count <= 0) {
        return 0;
    }
    return (uint32_t)((pqr_load64(bits->data) << (-position)) & mask);
}

static uint32_t back_read(back_bits *bits, unsigned count)
{
    uint32_t value = back_peek(bits, count);
    bits->left -= (int32_t)count;
    return value;
}

typedef struct {
    const uint8_t *start;
    const uint8_t *ptr;
    uint32_t container;
    unsigned consumed;
    int32_t padding;
    uint8_t small[8];
} stream_bits;

static pqr_status stream_init(stream_bits *bits, const uint8_t *data, size_t size)
{
    if (size == 0 || size > MAX_BLOCK_SIZE || data[size - 1] == 0) {
        return PQR_ERR_FORMAT;
    }
    unsigned top = highbit(data[size - 1]);
    bits->padding = 0;
    bits->start = data;
    if (size < 4) {
        memset(bits->small, 0, sizeof(bits->small));
        memcpy(bits->small + 4 - size, data, size);
        bits->padding = (int32_t)(4 - size) * 8;
        bits->start = bits->small;
        size = 4;
    }
    bits->ptr = bits->start + size - 4;
    bits->container = pqr_load32(bits->ptr);
    bits->consumed = 8u - top;
    return PQR_OK;
}

static inline void stream_reload(stream_bits *bits)
{
    size_t back = bits->consumed >> 3;
    size_t available = (size_t)(bits->ptr - bits->start);
    if (back > available) back = available;
    bits->ptr -= back;
    bits->consumed -= (unsigned)back * 8u;
    bits->container = pqr_load32(bits->ptr);
}

static inline uint32_t stream_read(stream_bits *bits, unsigned count)
{
    if (count == 0) {
        return 0;
    }
    if (bits->consumed + count > 32) {
        stream_reload(bits);
        if (bits->consumed + count > 32) {
            uint32_t low = bits->consumed < 32 ? (bits->container << bits->consumed) >> (32 - count) : 0;
            bits->consumed += count;
            return low;
        }
    }
    uint32_t value = (bits->container << bits->consumed) >> (32 - count);
    bits->consumed += count;
    return value;
}

static inline uint32_t stream_read_long(stream_bits *bits, unsigned count)
{
    if (count <= 24) {
        return stream_read(bits, count);
    }
    uint32_t high = stream_read(bits, count - 16);
    return high << 16 | stream_read(bits, 16);
}

static int32_t stream_remaining(const stream_bits *bits)
{
    return (int32_t)(bits->ptr - bits->start) * 8 + 32 - (int32_t)bits->consumed - bits->padding;
}

static pqr_status read_ncount(const uint8_t *input, size_t size, int16_t *norm, unsigned max_symbol,
                              unsigned max_log, unsigned *log, unsigned *symbols, size_t *consumed)
{
    forward_bits bits = { input, size, 0 };
    memset(norm, 0, FSE_MAX_SYMBOLS * sizeof(int16_t));
    unsigned table_log = forward_peek(&bits, 4) + 5;
    bits.bit += 4;
    if (table_log > max_log) {
        return PQR_ERR_FORMAT;
    }
    int32_t remaining = (1 << table_log) + 1;
    int32_t threshold = 1 << table_log;
    unsigned count_bits = table_log + 1;
    unsigned symbol = 0;
    bool previous_zero = false;
    while (remaining > 1 && symbol <= max_symbol) {
        if (previous_zero) {
            uint32_t repeat = forward_peek(&bits, 2);
            bits.bit += 2;
            while (repeat == 3) {
                symbol += 3;
                repeat = forward_peek(&bits, 2);
                bits.bit += 2;
            }
            symbol += repeat;
            if (symbol > max_symbol) {
                return PQR_ERR_FORMAT;
            }
        }
        int32_t max = (2 * threshold - 1) - remaining;
        uint32_t value = forward_peek(&bits, count_bits);
        int32_t count;
        if ((int32_t)(value & (uint32_t)(threshold - 1)) < max) {
            count = (int32_t)(value & (uint32_t)(threshold - 1));
            bits.bit += count_bits - 1;
        } else {
            count = (int32_t)(value & (uint32_t)(2 * threshold - 1));
            if (count >= threshold) count -= max;
            bits.bit += count_bits;
        }
        count--;
        remaining -= count < 0 ? -count : count;
        norm[symbol++] = (int16_t)count;
        previous_zero = count == 0;
        while (remaining < threshold) {
            count_bits--;
            threshold >>= 1;
        }
    }
    size_t used = (bits.bit + 7) >> 3;
    if (remaining != 1 || used > size || symbol > max_symbol + 1) {
        return PQR_ERR_FORMAT;
    }
    *log = table_log;
    *symbols = symbol;
    *consumed = used;
    return PQR_OK;
}

static pqr_status build_fse(fse_table *table, const int16_t *norm, unsigned symbols, unsigned log)
{
    uint32_t size = 1u << log;
    uint32_t high = size - 1;
    uint16_t next_state[FSE_MAX_SYMBOLS];
    for (unsigned s = 0; s < symbols; s++) {
        if (norm[s] == -1) {
            table->entries[high--].symbol = (uint8_t)s;
            next_state[s] = 1;
        } else {
            next_state[s] = (uint16_t)norm[s];
        }
    }
    uint32_t step = (size >> 1) + (size >> 3) + 3;
    uint32_t mask = size - 1;
    uint32_t position = 0;
    for (unsigned s = 0; s < symbols; s++) {
        for (int16_t i = 0; i < norm[s]; i++) {
            table->entries[position].symbol = (uint8_t)s;
            do {
                position = (position + step) & mask;
            } while (position > high);
        }
    }
    if (position != 0) {
        return PQR_ERR_FORMAT;
    }
    for (uint32_t u = 0; u < size; u++) {
        uint8_t s = table->entries[u].symbol;
        uint32_t state = next_state[s]++;
        if (state == 0) {
            return PQR_ERR_FORMAT;
        }
        unsigned bits = log - highbit(state);
        table->entries[u].bits = (uint8_t)bits;
        table->entries[u].next = (uint16_t)((state << bits) - size);
    }
    table->log = log;
    table->valid = true;
    return PQR_OK;
}

static void build_rle(fse_table *table, uint8_t symbol)
{
    table->entries[0] = (fse_entry){ symbol, 0, 0 };
    table->log = 0;
    table->valid = true;
}

static pqr_status read_weights(zstd_workspace *work, const uint8_t *input, size_t size, unsigned *count,
                               size_t *consumed)
{
    if (size < 1) {
        return PQR_ERR_FORMAT;
    }
    uint8_t header = input[0];
    if (header >= 128) {
        unsigned symbols = header - 127u;
        size_t bytes = (symbols + 1) / 2;
        if (bytes + 1 > size) {
            return PQR_ERR_FORMAT;
        }
        for (unsigned i = 0; i < symbols; i++) {
            uint8_t pair = input[1 + i / 2];
            work->weights[i] = (uint8_t)((i & 1u) ? pair & 0x0Fu : pair >> 4);
        }
        *count = symbols;
        *consumed = 1 + bytes;
        return PQR_OK;
    }
    if ((size_t)header + 1 > size || header == 0) {
        return PQR_ERR_FORMAT;
    }
    unsigned log;
    unsigned symbols;
    size_t used;
    pqr_status status = read_ncount(input + 1, header, work->norm, 15, WEIGHTS_MAX_LOG, &log, &symbols, &used);
    if (status == PQR_OK) {
        status = build_fse(&work->weights_table, work->norm, symbols, log);
    }
    if (status != PQR_OK) {
        return status;
    }
    back_bits bits;
    status = back_init(&bits, input + 1 + used, header - used);
    if (status != PQR_OK) {
        return status;
    }
    const fse_entry *entries = work->weights_table.entries;
    uint32_t state1 = back_read(&bits, log);
    uint32_t state2 = back_read(&bits, log);
    unsigned produced = 0;
    for (;;) {
        if (produced > HUF_MAX_SYMBOLS - 3) {
            return PQR_ERR_FORMAT;
        }
        work->weights[produced++] = entries[state1].symbol;
        state1 = entries[state1].next + back_read(&bits, entries[state1].bits);
        if (bits.left < 0) {
            work->weights[produced++] = entries[state2].symbol;
            break;
        }
        work->weights[produced++] = entries[state2].symbol;
        state2 = entries[state2].next + back_read(&bits, entries[state2].bits);
        if (bits.left < 0) {
            work->weights[produced++] = entries[state1].symbol;
            break;
        }
    }
    *count = produced;
    *consumed = 1 + (size_t)header;
    return PQR_OK;
}

static pqr_status build_huffman(zstd_workspace *work, unsigned count)
{
    uint32_t total = 0;
    for (unsigned i = 0; i < count; i++) {
        if (work->weights[i] > HUF_MAX_LOG + 1) return PQR_ERR_FORMAT;
        if (work->weights[i] > 0) total += 1u << (work->weights[i] - 1);
    }
    if (total == 0) {
        return PQR_ERR_FORMAT;
    }
    unsigned max_bits = highbit(total) + 1;
    uint32_t rest = (1u << max_bits) - total;
    if (max_bits > HUF_MAX_LOG || (rest & (rest - 1)) != 0 || count >= HUF_MAX_SYMBOLS) {
        return PQR_ERR_FORMAT;
    }
    work->weights[count++] = (uint8_t)(highbit(rest) + 1);
    uint32_t start[HUF_MAX_LOG + 2] = { 0 };
    uint32_t rank[HUF_MAX_LOG + 2] = { 0 };
    for (unsigned i = 0; i < count; i++) {
        rank[work->weights[i]]++;
    }
    uint32_t next = 0;
    for (unsigned weight = 1; weight <= max_bits; weight++) {
        start[weight] = next;
        next += rank[weight] << (weight - 1);
    }
    if (next != (1u << max_bits)) {
        return PQR_ERR_FORMAT;
    }
    for (unsigned symbol = 0; symbol < count; symbol++) {
        unsigned weight = work->weights[symbol];
        if (weight == 0) continue;
        uint32_t length = 1u << (weight - 1);
        huf_entry entry = { (uint8_t)symbol, (uint8_t)(max_bits + 1 - weight) };
        for (uint32_t k = 0; k < length; k++) {
            work->huffman[start[weight] + k] = entry;
        }
        start[weight] += length;
    }
    work->huffman_log = max_bits;
    work->huffman_valid = true;
    return PQR_OK;
}

static pqr_status decode_huffman_stream(const zstd_workspace *work, const uint8_t *input, size_t size,
                                        uint8_t *out, size_t count)
{
    if (size == 0 || size > MAX_BLOCK_SIZE || input[size - 1] == 0) {
        return PQR_ERR_FORMAT;
    }
    uint8_t small[8] = { 0 };
    const uint8_t *start = input;
    int32_t padding = 0;
    if (size < 4) {
        memcpy(small + 4 - size, input, size);
        start = small;
        padding = (int32_t)(4 - size) * 8;
        size = 4;
    }
    const uint8_t *ptr = start + size - 4;
    uint32_t container = pqr_load32(ptr);
    unsigned consumed = 8u - highbit(start[size - 1]);
    unsigned log = work->huffman_log;
    unsigned limit = 32u - log;
    unsigned shift = 32u - log;
    const huf_entry *table = work->huffman;
    for (size_t i = 0; i < count; i++) {
        if (consumed > limit) {
            size_t back = consumed >> 3;
            size_t available = (size_t)(ptr - start);
            if (back > available) back = available;
            ptr -= back;
            consumed -= (unsigned)back * 8u;
            container = pqr_load32(ptr);
            if (consumed >= 32) {
                return PQR_ERR_FORMAT;
            }
        }
        huf_entry entry = table[(container << consumed) >> shift];
        out[i] = entry.symbol;
        consumed += entry.bits;
    }
    int32_t remaining = (int32_t)(ptr - start) * 8 + 32 - (int32_t)consumed - padding;
    return remaining == 0 ? PQR_OK : PQR_ERR_FORMAT;
}

static pqr_status decode_literals(zstd_workspace *work, const uint8_t **cursor, const uint8_t *end,
                                  uint8_t *output_end, size_t room, const uint8_t **literals, size_t *literal_size,
                                  bool *in_output)
{
    const uint8_t *ip = *cursor;
    if (ip >= end) {
        return PQR_ERR_FORMAT;
    }
    uint8_t first = ip[0];
    unsigned type = first & 3u;
    unsigned format = (first >> 2) & 3u;
    size_t regenerated;
    if (type <= 1) {
        size_t header;
        if ((format & 1u) == 0) {
            regenerated = first >> 3;
            header = 1;
        } else if (format == 1) {
            if (end - ip < 2) return PQR_ERR_FORMAT;
            regenerated = (size_t)(first >> 4) + ((size_t)ip[1] << 4);
            header = 2;
        } else {
            if (end - ip < 3) return PQR_ERR_FORMAT;
            regenerated = (size_t)(first >> 4) + ((size_t)ip[1] << 4) + ((size_t)ip[2] << 12);
            header = 3;
        }
        if (regenerated > room) {
            return PQR_ERR_FORMAT;
        }
        ip += header;
        if (type == 0) {
            if ((size_t)(end - ip) < regenerated) return PQR_ERR_FORMAT;
            *literals = ip;
            *in_output = false;
            ip += regenerated;
        } else {
            if (ip >= end) return PQR_ERR_FORMAT;
            uint8_t *tail = output_end - regenerated;
            memset(tail, *ip++, regenerated);
            *literals = tail;
            *in_output = true;
        }
        *literal_size = regenerated;
        *cursor = ip;
        return PQR_OK;
    }
    size_t compressed;
    size_t header;
    unsigned streams = format == 0 ? 1 : 4;
    if (format <= 1) {
        if (end - ip < 3) return PQR_ERR_FORMAT;
        uint32_t value = (uint32_t)ip[0] | (uint32_t)ip[1] << 8 | (uint32_t)ip[2] << 16;
        regenerated = (value >> 4) & 0x3FFu;
        compressed = (value >> 14) & 0x3FFu;
        header = 3;
    } else if (format == 2) {
        if (end - ip < 4) return PQR_ERR_FORMAT;
        uint32_t value = pqr_load32(ip);
        regenerated = (value >> 4) & 0x3FFFu;
        compressed = (value >> 18) & 0x3FFFu;
        header = 4;
    } else {
        if (end - ip < 5) return PQR_ERR_FORMAT;
        uint64_t value = (uint64_t)pqr_load32(ip) | (uint64_t)ip[4] << 32;
        regenerated = (size_t)((value >> 4) & 0x3FFFFu);
        compressed = (size_t)((value >> 22) & 0x3FFFFu);
        header = 5;
    }
    ip += header;
    if ((size_t)(end - ip) < compressed || regenerated > room || regenerated > MAX_BLOCK_SIZE) {
        return PQR_ERR_FORMAT;
    }
    const uint8_t *data = ip;
    size_t data_size = compressed;
    if (type == 2) {
        unsigned count;
        size_t used;
        pqr_status status = read_weights(work, data, data_size, &count, &used);
        if (status == PQR_OK) {
            status = build_huffman(work, count);
        }
        if (status != PQR_OK) {
            return status;
        }
        data += used;
        data_size -= used;
    } else if (!work->huffman_valid) {
        return PQR_ERR_FORMAT;
    }
    uint8_t *tail = output_end - regenerated;
    pqr_status status;
    if (streams == 1) {
        status = decode_huffman_stream(work, data, data_size, tail, regenerated);
    } else {
        if (data_size < 6) return PQR_ERR_FORMAT;
        size_t sizes[4];
        sizes[0] = (size_t)data[0] | (size_t)data[1] << 8;
        sizes[1] = (size_t)data[2] | (size_t)data[3] << 8;
        sizes[2] = (size_t)data[4] | (size_t)data[5] << 8;
        size_t used = 6 + sizes[0] + sizes[1] + sizes[2];
        if (used > data_size) return PQR_ERR_FORMAT;
        sizes[3] = data_size - used;
        size_t segment = (regenerated + 3) / 4;
        if (segment * 3 > regenerated) return PQR_ERR_FORMAT;
        const uint8_t *stream = data + 6;
        status = PQR_OK;
        for (unsigned i = 0; i < 4 && status == PQR_OK; i++) {
            size_t produce = i < 3 ? segment : regenerated - 3 * segment;
            status = decode_huffman_stream(work, stream, sizes[i], tail + i * segment, produce);
            stream += sizes[i];
        }
    }
    if (status != PQR_OK) {
        return status;
    }
    *literals = tail;
    *literal_size = regenerated;
    *in_output = true;
    *cursor = ip + compressed;
    return PQR_OK;
}

static pqr_status setup_table(fse_table *table, unsigned mode, const uint8_t **cursor, const uint8_t *end,
                              const int16_t *defaults, unsigned default_symbols, unsigned default_log,
                              unsigned max_symbol, unsigned max_log, int16_t *norm)
{
    switch (mode) {
    case 0:
        return build_fse(table, defaults, default_symbols, default_log);
    case 1:
        if (*cursor >= end) return PQR_ERR_FORMAT;
        if (**cursor > max_symbol) return PQR_ERR_FORMAT;
        build_rle(table, *(*cursor)++);
        return PQR_OK;
    case 2: {
        unsigned log;
        unsigned symbols;
        size_t used;
        pqr_status status = read_ncount(*cursor, (size_t)(end - *cursor), norm, max_symbol, max_log, &log,
                                        &symbols, &used);
        if (status != PQR_OK) return status;
        *cursor += used;
        return build_fse(table, norm, symbols, log);
    }
    default:
        return table->valid ? PQR_OK : PQR_ERR_FORMAT;
    }
}

static void copy_forward(uint8_t *out, const uint8_t *in, size_t length, bool chunked)
{
    if (chunked) {
        for (size_t i = 0; i < length; i += 8) {
            pqr_store32(out + i, pqr_load32(in + i));
            pqr_store32(out + i + 4, pqr_load32(in + i + 4));
        }
        return;
    }
    for (size_t i = 0; i < length; i++) {
        out[i] = in[i];
    }
}

static uint32_t resolve_offset(uint32_t *repeat, uint32_t value, uint32_t literal_length)
{
    if (value > 3) {
        uint32_t offset = value - 3;
        repeat[2] = repeat[1];
        repeat[1] = repeat[0];
        repeat[0] = offset;
        return offset;
    }
    uint32_t index = value - 1 + (literal_length == 0 ? 1 : 0);
    if (index == 0) {
        return repeat[0];
    }
    uint32_t offset = index == 3 ? repeat[0] - 1 : repeat[index];
    if (index != 1) {
        repeat[2] = repeat[1];
    }
    repeat[1] = repeat[0];
    repeat[0] = offset;
    return offset;
}

static pqr_status decode_block(zstd_workspace *work, const uint8_t *ip, size_t size, uint8_t *frame_start,
                               uint8_t **cursor, uint8_t *output_end)
{
    const uint8_t *end = ip + size;
    uint8_t *op = *cursor;
    const uint8_t *literals;
    size_t literal_size;
    bool in_output;
    pqr_status status = decode_literals(work, &ip, end, output_end, (size_t)(output_end - op), &literals,
                                        &literal_size, &in_output);
    if (status != PQR_OK) {
        return status;
    }
    const uint8_t *literal_end = literals + literal_size;
    if (ip >= end) {
        return PQR_ERR_FORMAT;
    }
    uint32_t sequences = *ip++;
    if (sequences >= 128) {
        if (sequences < 255) {
            if (ip >= end) return PQR_ERR_FORMAT;
            sequences = ((sequences - 128) << 8) + *ip++;
        } else {
            if (end - ip < 2) return PQR_ERR_FORMAT;
            sequences = (uint32_t)ip[0] + ((uint32_t)ip[1] << 8) + 0x7F00u;
            ip += 2;
        }
    }
    if (sequences > 0) {
        if (ip >= end) return PQR_ERR_FORMAT;
        uint8_t modes = *ip++;
        if (modes & 3u) return PQR_ERR_FORMAT;
        status = setup_table(&work->literal_lengths, modes >> 6, &ip, end, ll_default, 36, 6, LL_MAX_SYMBOL,
                             LL_MAX_LOG, work->norm);
        if (status == PQR_OK) {
            status = setup_table(&work->offsets, (modes >> 4) & 3u, &ip, end, of_default, 29, 5, OF_MAX_SYMBOL,
                                 OF_MAX_LOG, work->norm);
        }
        if (status == PQR_OK) {
            status = setup_table(&work->match_lengths, (modes >> 2) & 3u, &ip, end, ml_default, 53, 6,
                                 ML_MAX_SYMBOL, ML_MAX_LOG, work->norm);
        }
        if (status != PQR_OK) {
            return status;
        }
        stream_bits bits;
        status = stream_init(&bits, ip, (size_t)(end - ip));
        if (status != PQR_OK) {
            return status;
        }
        const fse_entry *ll_table = work->literal_lengths.entries;
        const fse_entry *of_table = work->offsets.entries;
        const fse_entry *ml_table = work->match_lengths.entries;
        uint32_t ll_state = stream_read(&bits, work->literal_lengths.log);
        uint32_t of_state = stream_read(&bits, work->offsets.log);
        uint32_t ml_state = stream_read(&bits, work->match_lengths.log);
        for (uint32_t i = 0; i < sequences; i++) {
            unsigned of_code = of_table[of_state].symbol;
            unsigned ml_code = ml_table[ml_state].symbol;
            unsigned ll_code = ll_table[ll_state].symbol;
            if (of_code > OF_MAX_SYMBOL || ml_code > ML_MAX_SYMBOL || ll_code > LL_MAX_SYMBOL) {
                return PQR_ERR_FORMAT;
            }
            uint32_t offset_value = (1u << of_code) + stream_read_long(&bits, of_code);
            uint32_t match_length = ml_base[ml_code] + stream_read(&bits, ml_bits[ml_code]);
            uint32_t literal_length = ll_base[ll_code] + stream_read(&bits, ll_bits[ll_code]);
            uint32_t offset = resolve_offset(work->repeat, offset_value, literal_length);

            if ((size_t)(literal_end - literals) < literal_length
                || (size_t)(output_end - op) < (size_t)literal_length + match_length) {
                return PQR_ERR_FORMAT;
            }
            bool literal_gap = !in_output || (size_t)(literals - op) >= 16;
            copy_forward(op, literals, literal_length, literal_gap);
            op += literal_length;
            literals += literal_length;
            if (offset == 0 || offset > (size_t)(op - frame_start)) {
                return PQR_ERR_FORMAT;
            }
            if (!in_output || (size_t)(literals - (op + match_length)) >= 8) {
                pqr_copy_match(op, offset, match_length);
            } else {
                copy_forward(op, op - offset, match_length, false);
            }
            op += match_length;

            if (i + 1 < sequences) {
                ll_state = ll_table[ll_state].next + stream_read(&bits, ll_table[ll_state].bits);
                ml_state = ml_table[ml_state].next + stream_read(&bits, ml_table[ml_state].bits);
                of_state = of_table[of_state].next + stream_read(&bits, of_table[of_state].bits);
            }
        }
        if (stream_remaining(&bits) != 0) {
            return PQR_ERR_FORMAT;
        }
    } else if (ip != end) {
        return PQR_ERR_FORMAT;
    }
    size_t rest = (size_t)(literal_end - literals);
    if ((size_t)(output_end - op) < rest) {
        return PQR_ERR_FORMAT;
    }
    memmove(op, literals, rest);
    *cursor = op + rest;
    return PQR_OK;
}

size_t pqr_zstd_workspace(void)
{
    return sizeof(zstd_workspace);
}

pqr_status pqr_zstd_decompress(const uint8_t *input, size_t input_length, uint8_t *output, size_t output_length,
                               void *workspace)
{
    zstd_workspace *work = workspace;
    const uint8_t *ip = input;
    const uint8_t *end = input + input_length;
    uint8_t *op = output;
    uint8_t *output_end = output + output_length;
    while (ip < end) {
        if (end - ip < 4) return PQR_ERR_FORMAT;
        uint32_t magic = pqr_load32(ip);
        if ((magic & SKIPPABLE_MASK) == SKIPPABLE_MAGIC) {
            if (end - ip < 8) return PQR_ERR_FORMAT;
            uint32_t skip = pqr_load32(ip + 4);
            if ((size_t)(end - ip) - 8 < skip) return PQR_ERR_FORMAT;
            ip += 8 + skip;
            continue;
        }
        if (magic != ZSTD_MAGIC) return PQR_ERR_FORMAT;
        ip += 4;
        if (ip >= end) return PQR_ERR_FORMAT;
        uint8_t descriptor = *ip++;
        unsigned content_flag = descriptor >> 6;
        bool single_segment = (descriptor >> 5) & 1u;
        bool checksum = (descriptor >> 2) & 1u;
        unsigned dictionary_flag = descriptor & 3u;
        if (descriptor & 0x08u) return PQR_ERR_FORMAT;
        static const uint8_t dictionary_bytes[4] = { 0, 1, 2, 4 };
        size_t header = (single_segment ? 0 : 1) + dictionary_bytes[dictionary_flag];
        size_t content_bytes = content_flag == 0 ? (single_segment ? 1 : 0) : (size_t)1 << content_flag;
        if ((size_t)(end - ip) < header + content_bytes) return PQR_ERR_FORMAT;
        const uint8_t *dictionary = ip + (single_segment ? 0 : 1);
        for (unsigned i = 0; i < dictionary_bytes[dictionary_flag]; i++) {
            if (dictionary[i] != 0) return PQR_ERR_UNSUPPORTED;
        }
        ip += header + content_bytes;

        uint8_t *frame_start = op;
        work->repeat[0] = 1;
        work->repeat[1] = 4;
        work->repeat[2] = 8;
        work->huffman_valid = false;
        work->literal_lengths.valid = false;
        work->offsets.valid = false;
        work->match_lengths.valid = false;
        for (;;) {
            if (end - ip < 3) return PQR_ERR_FORMAT;
            uint32_t block = (uint32_t)ip[0] | (uint32_t)ip[1] << 8 | (uint32_t)ip[2] << 16;
            ip += 3;
            bool last = block & 1u;
            unsigned type = (block >> 1) & 3u;
            size_t size = block >> 3;
            if (type == 0) {
                if ((size_t)(end - ip) < size || (size_t)(output_end - op) < size) return PQR_ERR_FORMAT;
                memcpy(op, ip, size);
                ip += size;
                op += size;
            } else if (type == 1) {
                if (ip >= end || (size_t)(output_end - op) < size) return PQR_ERR_FORMAT;
                memset(op, *ip++, size);
                op += size;
            } else if (type == 2) {
                if ((size_t)(end - ip) < size || size > MAX_BLOCK_SIZE) return PQR_ERR_FORMAT;
                pqr_status status = decode_block(work, ip, size, frame_start, &op, output_end);
                if (status != PQR_OK) return status;
                ip += size;
            } else {
                return PQR_ERR_FORMAT;
            }
            if (last) break;
        }
        if (checksum) {
            if (end - ip < 4) return PQR_ERR_FORMAT;
            ip += 4;
        }
    }
    return op == output_end ? PQR_OK : PQR_ERR_FORMAT;
}
