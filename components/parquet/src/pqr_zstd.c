#include <stddef.h>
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
} fse_table;

typedef struct {
    uint32_t base;
    uint32_t meta;
} seq_entry;

typedef struct {
    const seq_entry *active;
    unsigned log;
} seq_table;

typedef struct {
    uint8_t symbol;
    uint8_t bits;
} huf_entry;

typedef struct {
    seq_table literal_lengths;
    seq_table match_lengths;
    seq_table offsets;
    seq_entry literal_length_entries[1u << LL_MAX_LOG];
    seq_entry match_length_entries[1u << ML_MAX_LOG];
    seq_entry offset_entries[1u << OF_MAX_LOG];
    fse_table scratch;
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
static const seq_entry ll_predefined[64] = {
    { 0u, 0x400u }, { 0u, 0x100400u }, { 1u, 0x200500u }, { 3u, 0x500u },
    { 4u, 0x500u }, { 6u, 0x500u }, { 7u, 0x500u }, { 9u, 0x500u },
    { 10u, 0x500u }, { 12u, 0x500u }, { 14u, 0x600u }, { 16u, 0x501u },
    { 20u, 0x501u }, { 22u, 0x501u }, { 28u, 0x502u }, { 32u, 0x503u },
    { 48u, 0x504u }, { 64u, 0x200506u }, { 128u, 0x507u }, { 256u, 0x608u },
    { 1024u, 0x60au }, { 4096u, 0x60cu }, { 0u, 0x200400u }, { 1u, 0x400u },
    { 2u, 0x500u }, { 4u, 0x200500u }, { 5u, 0x500u }, { 7u, 0x200500u },
    { 8u, 0x500u }, { 10u, 0x200500u }, { 11u, 0x500u }, { 13u, 0x600u },
    { 16u, 0x200501u }, { 18u, 0x501u }, { 22u, 0x200501u }, { 24u, 0x502u },
    { 32u, 0x200503u }, { 40u, 0x503u }, { 64u, 0x406u }, { 64u, 0x100406u },
    { 128u, 0x200507u }, { 512u, 0x609u }, { 2048u, 0x60bu }, { 0u, 0x300400u },
    { 1u, 0x100400u }, { 2u, 0x200500u }, { 3u, 0x200500u }, { 5u, 0x200500u },
    { 6u, 0x200500u }, { 8u, 0x200500u }, { 9u, 0x200500u }, { 11u, 0x200500u },
    { 12u, 0x200500u }, { 15u, 0x600u }, { 18u, 0x200501u }, { 20u, 0x200501u },
    { 24u, 0x200502u }, { 28u, 0x200502u }, { 40u, 0x200503u }, { 48u, 0x200504u },
    { 65536u, 0x610u }, { 32768u, 0x60fu }, { 16384u, 0x60eu }, { 8192u, 0x60du },
};

static const seq_entry ml_predefined[64] = {
    { 3u, 0x600u }, { 4u, 0x400u }, { 5u, 0x200500u }, { 6u, 0x500u },
    { 8u, 0x500u }, { 9u, 0x500u }, { 11u, 0x500u }, { 13u, 0x600u },
    { 16u, 0x600u }, { 19u, 0x600u }, { 22u, 0x600u }, { 25u, 0x600u },
    { 28u, 0x600u }, { 31u, 0x600u }, { 34u, 0x600u }, { 37u, 0x601u },
    { 41u, 0x601u }, { 47u, 0x602u }, { 59u, 0x603u }, { 83u, 0x604u },
    { 131u, 0x607u }, { 515u, 0x609u }, { 4u, 0x100400u }, { 5u, 0x400u },
    { 6u, 0x200500u }, { 7u, 0x500u }, { 9u, 0x200500u }, { 10u, 0x500u },
    { 12u, 0x600u }, { 15u, 0x600u }, { 18u, 0x600u }, { 21u, 0x600u },
    { 24u, 0x600u }, { 27u, 0x600u }, { 30u, 0x600u }, { 33u, 0x600u },
    { 35u, 0x601u }, { 39u, 0x601u }, { 43u, 0x602u }, { 51u, 0x603u },
    { 67u, 0x604u }, { 99u, 0x605u }, { 259u, 0x608u }, { 4u, 0x200400u },
    { 4u, 0x300400u }, { 5u, 0x100400u }, { 7u, 0x200500u }, { 8u, 0x200500u },
    { 10u, 0x200500u }, { 11u, 0x200500u }, { 14u, 0x600u }, { 17u, 0x600u },
    { 20u, 0x600u }, { 23u, 0x600u }, { 26u, 0x600u }, { 29u, 0x600u },
    { 32u, 0x600u }, { 65539u, 0x610u }, { 32771u, 0x60fu }, { 16387u, 0x60eu },
    { 8195u, 0x60du }, { 4099u, 0x60cu }, { 2051u, 0x60bu }, { 1027u, 0x60au },
};

static const seq_entry of_predefined[32] = {
    { 1u, 0x500u }, { 64u, 0x406u }, { 512u, 0x509u }, { 32768u, 0x50fu },
    { 2097152u, 0x515u }, { 8u, 0x503u }, { 128u, 0x407u }, { 4096u, 0x50cu },
    { 262144u, 0x512u }, { 8388608u, 0x517u }, { 32u, 0x505u }, { 256u, 0x408u },
    { 16384u, 0x50eu }, { 1048576u, 0x514u }, { 4u, 0x502u }, { 128u, 0x100407u },
    { 2048u, 0x50bu }, { 131072u, 0x511u }, { 4194304u, 0x516u }, { 16u, 0x504u },
    { 256u, 0x100408u }, { 8192u, 0x50du }, { 524288u, 0x513u }, { 2u, 0x501u },
    { 64u, 0x100406u }, { 1024u, 0x50au }, { 65536u, 0x510u }, { 268435456u, 0x51cu },
    { 134217728u, 0x51bu }, { 67108864u, 0x51au }, { 33554432u, 0x519u }, { 16777216u, 0x518u },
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
} stream_bits;

static pqr_status stream_init(stream_bits *bits, const uint8_t *data, size_t size, uint8_t *small)
{
    if (size == 0 || size > MAX_BLOCK_SIZE || data[size - 1] == 0) {
        return PQR_ERR_FORMAT;
    }
    unsigned top = highbit(data[size - 1]);
    bits->padding = 0;
    bits->start = data;
    if (size < 4) {
        memset(small, 0, 4);
        memcpy(small + 4 - size, data, size);
        bits->padding = (int32_t)(4 - size) * 8;
        bits->start = small;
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

static inline uint32_t stream_take(stream_bits *bits, unsigned count)
{
    uint32_t value = (bits->container << (bits->consumed & 31u)) >> 1 >> (31u - count);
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
    return PQR_OK;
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
        status = build_fse(&work->scratch, work->norm, symbols, log);
    }
    if (status != PQR_OK) {
        return status;
    }
    back_bits bits;
    status = back_init(&bits, input + 1 + used, header - used);
    if (status != PQR_OK) {
        return status;
    }
    const fse_entry *entries = work->scratch.entries;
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

static inline uint8_t huf_decode(stream_bits *stream, const huf_entry *table, unsigned shift)
{
    if (stream->consumed > shift) {
        stream_reload(stream);
    }
    huf_entry entry = table[(stream->container << (stream->consumed & 31u)) >> shift];
    stream->consumed += entry.bits;
    return entry.symbol;
}

static bool huf_finished(const stream_bits *stream)
{
    return stream_remaining(stream) == 0 && stream->consumed <= 32;
}

static pqr_status decode_huffman_stream(const zstd_workspace *work, const uint8_t *input, size_t size,
                                        uint8_t *out, size_t count)
{
    stream_bits stream;
    uint8_t small[4];
    pqr_status status = stream_init(&stream, input, size, small);
    if (status != PQR_OK) return status;
    const huf_entry *table = work->huffman;
    unsigned shift = 32u - work->huffman_log;
    for (size_t i = 0; i < count; i++) {
        out[i] = huf_decode(&stream, table, shift);
    }
    return huf_finished(&stream) ? PQR_OK : PQR_ERR_FORMAT;
}

static pqr_status decode_huffman_pair(const zstd_workspace *work, const uint8_t *data, size_t first_size,
                                      size_t second_size, uint8_t *first, uint8_t *second, size_t count,
                                      size_t second_count)
{
    stream_bits a;
    stream_bits b;
    uint8_t small_a[4];
    uint8_t small_b[4];
    pqr_status status = stream_init(&a, data, first_size, small_a);
    if (status == PQR_OK) status = stream_init(&b, data + first_size, second_size, small_b);
    if (status != PQR_OK) return status;
    const huf_entry *table = work->huffman;
    unsigned shift = 32u - work->huffman_log;
    size_t shared = count < second_count ? count : second_count;
    for (size_t i = 0; i < shared; i++) {
        first[i] = huf_decode(&a, table, shift);
        second[i] = huf_decode(&b, table, shift);
    }
    for (size_t i = shared; i < count; i++) {
        first[i] = huf_decode(&a, table, shift);
    }
    for (size_t i = shared; i < second_count; i++) {
        second[i] = huf_decode(&b, table, shift);
    }
    return huf_finished(&a) && huf_finished(&b) ? PQR_OK : PQR_ERR_FORMAT;
}

static pqr_status decode_huffman_four(const zstd_workspace *work, const uint8_t *data, const size_t *sizes,
                                      uint8_t *out, size_t segment, size_t last)
{
    pqr_status status = decode_huffman_pair(work, data, sizes[0], sizes[1], out, out + segment, segment, segment);
    if (status != PQR_OK) return status;
    data += sizes[0] + sizes[1];
    return decode_huffman_pair(work, data, sizes[2], sizes[3], out + 2 * segment, out + 3 * segment, segment, last);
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
        status = decode_huffman_four(work, data + 6, sizes, tail, segment, regenerated - 3 * segment);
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

static seq_entry sequence_entry(unsigned symbol, const uint32_t *base, const uint8_t *extra, uint8_t bits,
                                uint16_t next)
{
    uint32_t extra_bits = extra ? extra[symbol] : symbol;
    return (seq_entry){ base ? base[symbol] : 1u << symbol, extra_bits | (uint32_t)bits << 8 | (uint32_t)next << 16 };
}

static pqr_status setup_table(zstd_workspace *work, seq_table *table, seq_entry *storage, unsigned mode,
                              const uint8_t **cursor, const uint8_t *end, const seq_entry *predefined,
                              unsigned predefined_log, const uint32_t *base, const uint8_t *extra,
                              unsigned max_symbol, unsigned max_log)
{
    switch (mode) {
    case 0:
        table->active = predefined;
        table->log = predefined_log;
        return PQR_OK;
    case 1:
        if (*cursor >= end || **cursor > max_symbol) return PQR_ERR_FORMAT;
        storage[0] = sequence_entry(*(*cursor)++, base, extra, 0, 0);
        table->active = storage;
        table->log = 0;
        return PQR_OK;
    case 2: {
        unsigned log;
        unsigned symbols;
        size_t used;
        pqr_status status = read_ncount(*cursor, (size_t)(end - *cursor), work->norm, max_symbol, max_log, &log,
                                        &symbols, &used);
        if (status == PQR_OK) {
            status = build_fse(&work->scratch, work->norm, symbols, log);
        }
        if (status != PQR_OK) return status;
        *cursor += used;
        for (uint32_t u = 0; u < (1u << log); u++) {
            fse_entry entry = work->scratch.entries[u];
            storage[u] = sequence_entry(entry.symbol, base, extra, entry.bits, entry.next);
        }
        table->active = storage;
        table->log = log;
        return PQR_OK;
    }
    default:
        return table->active ? PQR_OK : PQR_ERR_FORMAT;
    }
}

static void copy_forward(uint8_t *out, const uint8_t *in, size_t length)
{
    size_t i = 0;
    if (in - out >= 8 || out - in >= 8) {
        for (; i + 8 <= length; i += 8) {
            uint32_t low = pqr_load32(in + i);
            uint32_t high = pqr_load32(in + i + 4);
            pqr_store32(out + i, low);
            pqr_store32(out + i + 4, high);
        }
    }
    for (; i < length; i++) {
        out[i] = in[i];
    }
}

static void copy_match_bounded(uint8_t *out, size_t offset, size_t length, ptrdiff_t room)
{
    size_t bulk = 0;
    if (room >= (ptrdiff_t)length + 8) {
        bulk = length;
    } else if (length > 8) {
        bulk = length - 8;
    }
    pqr_copy_match(out, offset, bulk);
    copy_forward(out + bulk, out + bulk - offset, length - bulk);
}

#define SEQUENCE_BATCH 32u

typedef struct {
    uint32_t literal_length;
    uint32_t match_length;
    uint32_t offset;
} sequence;

typedef struct {
    const seq_entry *ll_table;
    const seq_entry *ml_table;
    const seq_entry *of_table;
    uint32_t ll_state;
    uint32_t ml_state;
    uint32_t of_state;
    uint32_t repeat[3];
    unsigned last_state_bits;
} sequence_decoder;

typedef struct {
    uint8_t *op;
    const uint8_t *literals;
    const uint8_t *literal_end;
    uint8_t *output_end;
    const uint8_t *frame_start;
    bool in_output;
} sequence_output;

static void decode_sequences(sequence_decoder *decoder, stream_bits *stream, sequence *out, uint32_t count)
{
    stream_bits bits = *stream;
    const seq_entry *ll_table = decoder->ll_table;
    const seq_entry *ml_table = decoder->ml_table;
    const seq_entry *of_table = decoder->of_table;
    uint32_t ll_state = decoder->ll_state;
    uint32_t ml_state = decoder->ml_state;
    uint32_t of_state = decoder->of_state;
    uint32_t rep0 = decoder->repeat[0];
    uint32_t rep1 = decoder->repeat[1];
    uint32_t rep2 = decoder->repeat[2];
    seq_entry ll = { 0, 0 };
    seq_entry ml = { 0, 0 };
    seq_entry of = { 0, 0 };
    for (sequence *end = out + count; out < end; out++) {
        ll = ll_table[ll_state];
        ml = ml_table[ml_state];
        of = of_table[of_state];
        unsigned of_extra = of.meta & 0xFFu;
        unsigned ml_extra = ml.meta & 0xFFu;
        unsigned ll_extra = ll.meta & 0xFFu;
        unsigned extra_total = of_extra + ml_extra + ll_extra;
        if (bits.consumed + extra_total > 32) stream_reload(&bits);
        uint32_t offset_value;
        uint32_t match_length;
        uint32_t literal_length;
        if (extra_total <= 25) {
            offset_value = of.base;
            match_length = ml.base;
            literal_length = ll.base;
            if (of_extra) offset_value += stream_take(&bits, of_extra);
            if (ml_extra) match_length += stream_take(&bits, ml_extra);
            if (ll_extra) literal_length += stream_take(&bits, ll_extra);
        } else {
            offset_value = of.base + stream_read_long(&bits, of_extra);
            match_length = ml.base + stream_read(&bits, ml_extra);
            literal_length = ll.base + stream_read(&bits, ll_extra);
        }
        if (offset_value > 3) {
            rep2 = rep1;
            rep1 = rep0;
            rep0 = offset_value - 3;
        } else {
            uint32_t index = offset_value - 1 + (literal_length == 0 ? 1 : 0);
            if (index != 0) {
                uint32_t chosen = index == 1 ? rep1 : index == 2 ? rep2 : rep0 - 1;
                if (index != 1) rep2 = rep1;
                rep1 = rep0;
                rep0 = chosen;
            }
        }
        out->literal_length = literal_length;
        out->match_length = match_length;
        out->offset = rep0;
        unsigned ll_state_bits = (ll.meta >> 8) & 0xFFu;
        unsigned ml_state_bits = (ml.meta >> 8) & 0xFFu;
        unsigned of_state_bits = (of.meta >> 8) & 0xFFu;
        if (bits.consumed + ll_state_bits + ml_state_bits > 32) stream_reload(&bits);
        ll_state = ll.meta >> 16;
        ml_state = ml.meta >> 16;
        of_state = of.meta >> 16;
        if (ll_state_bits) ll_state += stream_take(&bits, ll_state_bits);
        if (ml_state_bits) ml_state += stream_take(&bits, ml_state_bits);
        if (bits.consumed + of_state_bits > 32) stream_reload(&bits);
        if (of_state_bits) of_state += stream_take(&bits, of_state_bits);
    }
    decoder->ll_state = ll_state;
    decoder->ml_state = ml_state;
    decoder->of_state = of_state;
    decoder->repeat[0] = rep0;
    decoder->repeat[1] = rep1;
    decoder->repeat[2] = rep2;
    decoder->last_state_bits = ((ll.meta >> 8) & 0xFFu) + ((ml.meta >> 8) & 0xFFu) + ((of.meta >> 8) & 0xFFu);
    *stream = bits;
}

static pqr_status execute_sequences(sequence_output *output, const sequence *sequences, uint32_t count)
{
    uint8_t *op = output->op;
    const uint8_t *literals = output->literals;
    const uint8_t *literal_end = output->literal_end;
    uint8_t *output_end = output->output_end;
    const uint8_t *frame_start = output->frame_start;
    bool in_output = output->in_output;
    for (const sequence *end = sequences + count; sequences < end; sequences++) {
        uint32_t literal_length = sequences->literal_length;
        uint32_t match_length = sequences->match_length;
        uint32_t offset = sequences->offset;
        ptrdiff_t headroom = in_output ? literals - op : output_end - op;
        uint8_t *match;
        if (literal_length <= 16 && match_length <= 16 && offset >= 4 && headroom >= 32
            && literal_end - literals >= 16) {
            match = op + literal_length;
            if (offset > (size_t)(match - frame_start)) {
                return PQR_ERR_FORMAT;
            }
            pqr_copy8(op, literals);
            if (literal_length > 8) pqr_copy8(op + 8, literals + 8);
            if (offset >= 8) {
                pqr_copy8(match, match - offset);
                if (match_length > 8) pqr_copy8(match + 8, match + 8 - offset);
            } else {
                pqr_copy16_trailing(match, match - offset);
            }
        } else {
            if ((size_t)(literal_end - literals) < literal_length
                || (size_t)(output_end - op) < (size_t)literal_length + match_length) {
                return PQR_ERR_FORMAT;
            }
            match = op + literal_length;
            if (offset == 0 || offset > (size_t)(match - frame_start)) {
                return PQR_ERR_FORMAT;
            }
            if (in_output) {
                copy_forward(op, literals, literal_length);
            } else {
                memcpy(op, literals, literal_length);
            }
            copy_match_bounded(match, offset, match_length, in_output ? headroom : output_end - match);
        }
        op = match + match_length;
        literals += literal_length;
    }
    output->op = op;
    output->literals = literals;
    return PQR_OK;
}

static pqr_status decode_block(zstd_workspace *work, const uint8_t *ip, size_t size, uint8_t *frame_start,
                               uint8_t **cursor, uint8_t *output_end)
{
    const uint8_t *end = ip + size;
    sequence_output output = { .op = *cursor, .output_end = output_end, .frame_start = frame_start };
    size_t literal_size;
    pqr_status status = decode_literals(work, &ip, end, output_end, (size_t)(output_end - output.op),
                                        &output.literals, &literal_size, &output.in_output);
    if (status != PQR_OK) {
        return status;
    }
    output.literal_end = output.literals + literal_size;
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
        status = setup_table(work, &work->literal_lengths, work->literal_length_entries, modes >> 6, &ip, end,
                             ll_predefined, 6, ll_base, ll_bits, LL_MAX_SYMBOL, LL_MAX_LOG);
        if (status == PQR_OK) {
            status = setup_table(work, &work->offsets, work->offset_entries, (modes >> 4) & 3u, &ip, end,
                                 of_predefined, 5, NULL, NULL, OF_MAX_SYMBOL, OF_MAX_LOG);
        }
        if (status == PQR_OK) {
            status = setup_table(work, &work->match_lengths, work->match_length_entries, (modes >> 2) & 3u, &ip,
                                 end, ml_predefined, 6, ml_base, ml_bits, ML_MAX_SYMBOL, ML_MAX_LOG);
        }
        if (status != PQR_OK) {
            return status;
        }
        stream_bits bits;
        uint8_t small[4];
        status = stream_init(&bits, ip, (size_t)(end - ip), small);
        if (status != PQR_OK) {
            return status;
        }
        sequence_decoder decoder = {
            .ll_table = work->literal_lengths.active,
            .ml_table = work->match_lengths.active,
            .of_table = work->offsets.active,
            .repeat = { work->repeat[0], work->repeat[1], work->repeat[2] },
        };
        decoder.ll_state = stream_read(&bits, work->literal_lengths.log);
        decoder.of_state = stream_read(&bits, work->offsets.log);
        decoder.ml_state = stream_read(&bits, work->match_lengths.log);
        sequence batch[SEQUENCE_BATCH];
        for (uint32_t remaining = sequences; remaining > 0;) {
            uint32_t count = remaining < SEQUENCE_BATCH ? remaining : SEQUENCE_BATCH;
            remaining -= count;
            decode_sequences(&decoder, &bits, batch, count);
            status = execute_sequences(&output, batch, count);
            if (status != PQR_OK) {
                return status;
            }
        }
        work->repeat[0] = decoder.repeat[0];
        work->repeat[1] = decoder.repeat[1];
        work->repeat[2] = decoder.repeat[2];
        if (stream_remaining(&bits) + (int32_t)decoder.last_state_bits != 0) {
            return PQR_ERR_FORMAT;
        }
    } else if (ip != end) {
        return PQR_ERR_FORMAT;
    }
    size_t rest = (size_t)(output.literal_end - output.literals);
    if ((size_t)(output_end - output.op) < rest) {
        return PQR_ERR_FORMAT;
    }
    if (output.in_output) {
        copy_forward(output.op, output.literals, rest);
    } else {
        memcpy(output.op, output.literals, rest);
    }
    *cursor = output.op + rest;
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
        work->literal_lengths.active = NULL;
        work->offsets.active = NULL;
        work->match_lengths.active = NULL;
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
