#include <string.h>

#include "miniz.h"
#include "pqr_internal.h"

#define GZIP_HEADER_SIZE 10u
#define GZIP_TRAILER_SIZE 8u
#define GZIP_FLAG_HCRC 0x02u
#define GZIP_FLAG_EXTRA 0x04u
#define GZIP_FLAG_NAME 0x08u
#define GZIP_FLAG_COMMENT 0x10u
#define SNAPPY_FAST_INPUT 21
#define SNAPPY_FAST_OUTPUT 72

static void copy_chunks(uint8_t *out, const uint8_t *in, size_t length)
{
    for (size_t i = 0; i < length; i += 8) {
        pqr_store32(out + i, pqr_load32(in + i));
        pqr_store32(out + i + 4, pqr_load32(in + i + 4));
    }
}

static void copy_literal(uint8_t *out, const uint8_t *in, size_t length)
{
    if (length <= 64) {
        copy_chunks(out, in, length);
        return;
    }
    memcpy(out, in, length);
}

pqr_status pqr_snappy_decompress(const uint8_t *input, size_t input_length, uint8_t *output, size_t output_length)
{
    const uint8_t *ip = input;
    const uint8_t *end = input + input_length;
    uint64_t expected = 0;
    for (unsigned shift = 0;; shift += 7) {
        if (ip >= end || shift > 28) return PQR_ERR_FORMAT;
        uint8_t byte = *ip++;
        expected |= (uint64_t)(byte & 0x7Fu) << shift;
        if ((byte & 0x80u) == 0) break;
    }
    if (expected != output_length) {
        return PQR_ERR_FORMAT;
    }
    uint8_t *op = output;
    uint8_t *op_end = output + output_length;
    while (ip < end) {
        if (end - ip >= SNAPPY_FAST_INPUT && op_end - op >= SNAPPY_FAST_OUTPUT) {
            uint8_t fast = *ip;
            unsigned kind = fast & 3u;
            if (kind == 0 && fast < (16u << 2)) {
                size_t length = (size_t)(fast >> 2) + 1;
                copy_chunks(op, ip + 1, 16);
                ip += 1 + length;
                op += length;
                continue;
            }
            if (kind == 1 || kind == 2) {
                size_t length = kind == 1 ? ((fast >> 2) & 7u) + 4 : (size_t)(fast >> 2) + 1;
                size_t offset = kind == 1 ? ((size_t)(fast >> 5) << 8) | ip[1] : (size_t)ip[1] | (size_t)ip[2] << 8;
                if (offset == 0 || offset > (size_t)(op - output)) {
                    return PQR_ERR_FORMAT;
                }
                ip += kind == 1 ? 2 : 3;
                pqr_copy_match(op, offset, length);
                op += length;
                continue;
            }
        }
        uint8_t tag = *ip++;
        size_t length;
        size_t offset;
        switch (tag & 3u) {
        case 0:
            length = (size_t)(tag >> 2) + 1;
            if (length > 60) {
                size_t extra = length - 60;
                if ((size_t)(end - ip) < extra) return PQR_ERR_FORMAT;
                length = 0;
                for (size_t i = 0; i < extra; i++) length |= (size_t)ip[i] << (8 * i);
                length += 1;
                ip += extra;
            }
            if ((size_t)(end - ip) < length || (size_t)(op_end - op) < length) return PQR_ERR_FORMAT;
            if ((size_t)(end - ip) >= 16 + length) {
                copy_literal(op, ip, length);
            } else if (length <= 64 && (size_t)(end - ip) >= length + 8) {
                copy_chunks(op, ip, length);
            } else {
                memcpy(op, ip, length);
            }
            ip += length;
            op += length;
            continue;
        case 1:
            if (ip >= end) return PQR_ERR_FORMAT;
            length = ((tag >> 2) & 7u) + 4;
            offset = ((size_t)(tag >> 5) << 8) | *ip++;
            break;
        case 2:
            if (end - ip < 2) return PQR_ERR_FORMAT;
            length = (size_t)(tag >> 2) + 1;
            offset = (size_t)ip[0] | (size_t)ip[1] << 8;
            ip += 2;
            break;
        default:
            if (end - ip < 4) return PQR_ERR_FORMAT;
            length = (size_t)(tag >> 2) + 1;
            offset = pqr_load32(ip);
            ip += 4;
            break;
        }
        if (offset == 0 || offset > (size_t)(op - output) || (size_t)(op_end - op) < length) {
            return PQR_ERR_FORMAT;
        }
        pqr_copy_match(op, offset, length);
        op += length;
    }
    return op == op_end ? PQR_OK : PQR_ERR_FORMAT;
}

pqr_status pqr_lz4_decompress(const uint8_t *input, size_t input_length, uint8_t *output, size_t output_length,
                              size_t *produced)
{
    const uint8_t *ip = input;
    const uint8_t *end = input + input_length;
    uint8_t *op = output;
    uint8_t *op_end = output + output_length;
    while (ip < end) {
        uint8_t token = *ip++;
        size_t literal = token >> 4;
        if (literal == 15) {
            uint8_t extra;
            do {
                if (ip >= end) return PQR_ERR_FORMAT;
                extra = *ip++;
                literal += extra;
            } while (extra == 255);
        }
        if ((size_t)(end - ip) < literal || (size_t)(op_end - op) < literal) return PQR_ERR_FORMAT;
        memcpy(op, ip, literal);
        ip += literal;
        op += literal;
        if (ip == end) break;
        if (end - ip < 2) return PQR_ERR_FORMAT;
        size_t offset = (size_t)ip[0] | (size_t)ip[1] << 8;
        ip += 2;
        size_t match = token & 15u;
        if (match == 15) {
            uint8_t extra;
            do {
                if (ip >= end) return PQR_ERR_FORMAT;
                extra = *ip++;
                match += extra;
            } while (extra == 255);
        }
        match += 4;
        if (offset == 0 || offset > (size_t)(op - output) || (size_t)(op_end - op) < match) {
            return PQR_ERR_FORMAT;
        }
        pqr_copy_match(op, offset, match);
        op += match;
    }
    *produced = (size_t)(op - output);
    return PQR_OK;
}

static pqr_status lz4_hadoop(const uint8_t *input, size_t input_length, uint8_t *output, size_t output_length)
{
    const uint8_t *ip = input;
    const uint8_t *end = input + input_length;
    size_t written = 0;
    while (end - ip >= 8 && written < output_length) {
        uint32_t expanded = pqr_load_be32(ip);
        uint32_t compressed = pqr_load_be32(ip + 4);
        ip += 8;
        if (compressed > (size_t)(end - ip) || expanded > output_length - written) {
            return PQR_ERR_FORMAT;
        }
        size_t produced = 0;
        pqr_status status = pqr_lz4_decompress(ip, compressed, output + written, expanded, &produced);
        if (status != PQR_OK || produced != expanded) {
            return PQR_ERR_FORMAT;
        }
        ip += compressed;
        written += expanded;
    }
    return ip == end && written == output_length ? PQR_OK : PQR_ERR_FORMAT;
}

static pqr_status lz4_legacy(const uint8_t *input, size_t input_length, uint8_t *output, size_t output_length)
{
    if (lz4_hadoop(input, input_length, output, output_length) == PQR_OK) {
        return PQR_OK;
    }
    size_t produced = 0;
    pqr_status status = pqr_lz4_decompress(input, input_length, output, output_length, &produced);
    return status == PQR_OK && produced == output_length ? PQR_OK : PQR_ERR_FORMAT;
}

static pqr_status skip_gzip_header(const uint8_t **ip, const uint8_t *end)
{
    const uint8_t *p = *ip;
    if ((size_t)(end - p) < GZIP_HEADER_SIZE || p[0] != 0x1F || p[1] != 0x8B || p[2] != 8) {
        return PQR_ERR_FORMAT;
    }
    uint8_t flags = p[3];
    p += GZIP_HEADER_SIZE;
    if (flags & GZIP_FLAG_EXTRA) {
        if (end - p < 2) return PQR_ERR_FORMAT;
        size_t extra = (size_t)p[0] | (size_t)p[1] << 8;
        p += 2;
        if ((size_t)(end - p) < extra) return PQR_ERR_FORMAT;
        p += extra;
    }
    for (uint8_t flag = GZIP_FLAG_NAME; flag <= GZIP_FLAG_COMMENT; flag <<= 1) {
        if (flags & flag) {
            while (p < end && *p != 0) p++;
            if (p >= end) return PQR_ERR_FORMAT;
            p++;
        }
    }
    if (flags & GZIP_FLAG_HCRC) {
        if (end - p < 2) return PQR_ERR_FORMAT;
        p += 2;
    }
    *ip = p;
    return PQR_OK;
}

static pqr_status inflate_stream(tinfl_decompressor *state, const uint8_t **ip, const uint8_t *end, uint8_t *output,
                                 size_t *written, size_t output_length, uint32_t flags)
{
    tinfl_init(state);
    size_t in_size = (size_t)(end - *ip);
    size_t out_size = output_length - *written;
    tinfl_status status = tinfl_decompress(state, *ip, &in_size, output, output + *written, &out_size,
                                           flags | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    if (status != TINFL_STATUS_DONE) {
        return PQR_ERR_FORMAT;
    }
    *ip += in_size;
    *written += out_size;
    return PQR_OK;
}

static pqr_status gzip_decompress(const uint8_t *input, size_t input_length, uint8_t *output, size_t output_length,
                                  tinfl_decompressor *state)
{
    const uint8_t *ip = input;
    const uint8_t *end = input + input_length;
    size_t written = 0;
    if (input_length >= 2 && input[0] == 0x78 && ((input[0] << 8 | input[1]) % 31) == 0) {
        pqr_status status = inflate_stream(state, &ip, end, output, &written, output_length,
                                           TINFL_FLAG_PARSE_ZLIB_HEADER);
        return status == PQR_OK && written == output_length ? PQR_OK : PQR_ERR_FORMAT;
    }
    for (;;) {
        pqr_status status = skip_gzip_header(&ip, end);
        if (status == PQR_OK) {
            status = inflate_stream(state, &ip, end, output, &written, output_length, 0);
        }
        if (status != PQR_OK) {
            return status;
        }
        if (written == output_length) {
            return PQR_OK;
        }
        const uint8_t *next = NULL;
        for (size_t lookahead = 0; lookahead <= 4 && !next; lookahead++) {
            const uint8_t *candidate = ip + GZIP_TRAILER_SIZE - lookahead;
            if (end - candidate >= 3 && candidate[0] == 0x1F && candidate[1] == 0x8B && candidate[2] == 8) {
                next = candidate;
            }
        }
        if (!next) {
            return PQR_ERR_FORMAT;
        }
        ip = next;
    }
}

size_t pqr_codec_workspace(pqr_codec codec)
{
    switch (codec) {
    case PQR_CODEC_GZIP: return sizeof(tinfl_decompressor);
    case PQR_CODEC_ZSTD: return pqr_zstd_workspace();
    default: return 0;
    }
}

pqr_status pqr_decompress(pqr_codec codec, const uint8_t *input, size_t input_length, uint8_t *output,
                          size_t output_length, void *workspace)
{
    switch (codec) {
    case PQR_CODEC_UNCOMPRESSED:
        if (input_length != output_length) return PQR_ERR_FORMAT;
        memcpy(output, input, input_length);
        return PQR_OK;
    case PQR_CODEC_SNAPPY:
        return pqr_snappy_decompress(input, input_length, output, output_length);
    case PQR_CODEC_GZIP:
        return gzip_decompress(input, input_length, output, output_length, workspace);
    case PQR_CODEC_LZ4:
        return lz4_legacy(input, input_length, output, output_length);
    case PQR_CODEC_LZ4_RAW: {
        size_t produced = 0;
        pqr_status status = pqr_lz4_decompress(input, input_length, output, output_length, &produced);
        return status == PQR_OK && produced == output_length ? PQR_OK : PQR_ERR_FORMAT;
    }
    case PQR_CODEC_ZSTD:
        return pqr_zstd_decompress(input, input_length, output, output_length, workspace);
    case PQR_CODEC_LZO:
    case PQR_CODEC_BROTLI:
        return PQR_ERR_UNSUPPORTED;
    }
    return PQR_ERR_UNSUPPORTED;
}
