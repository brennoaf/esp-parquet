#include "pqw_footer.h"

#include <stdbool.h>
#include <string.h>

#include "pqw_bytes.h"
#include "pqw_crc32.h"
#include "pqw_thrift.h"

#define FOOTER_PIECE_CAPACITY (PQW_MAX_CREATED_BY + 32u)

typedef struct {
    uint8_t kind;
    uint32_t length;
    uint32_t aux;
} record_header;

typedef struct {
    const pqw_sink *sink;
    uint64_t written;
} counted_sink;

typedef struct {
    uint32_t column_count;
    uint32_t row_groups;
    uint64_t rows;
} journal_summary;

size_t pqw_journal_seal(uint8_t *record, uint8_t kind, uint32_t aux, size_t payload_length)
{
    record[0] = kind;
    pqw_store_le32(record + 1, (uint32_t)payload_length);
    pqw_store_le32(record + 5, aux);
    size_t covered = PQW_RECORD_HEADER_SIZE + payload_length;
    pqw_store_le32(record + covered, pqw_crc32_update(0, record, covered));
    return covered + PQW_RECORD_TRAILER_SIZE;
}

pqw_status pqw_journal_append(const pqw_journal *journal, uint8_t kind, uint32_t aux,
                              const uint8_t *first, size_t first_length,
                              const uint8_t *second, size_t second_length)
{
    size_t length = first_length + second_length;
    if (length > UINT32_MAX) {
        return PQW_ERR_ARGUMENT;
    }
    uint8_t header[PQW_RECORD_HEADER_SIZE];
    header[0] = kind;
    pqw_store_le32(header + 1, (uint32_t)length);
    pqw_store_le32(header + 5, aux);
    uint32_t crc = pqw_crc32_update(0, header, sizeof(header));
    crc = pqw_crc32_update(crc, first, first_length);
    crc = pqw_crc32_update(crc, second, second_length);
    uint8_t trailer[4];
    pqw_store_le32(trailer, crc);

    pqw_status status = journal->write(journal->context, header, sizeof(header));
    if (status == PQW_OK && first_length > 0) status = journal->write(journal->context, first, first_length);
    if (status == PQW_OK && second_length > 0) status = journal->write(journal->context, second, second_length);
    if (status == PQW_OK) status = journal->write(journal->context, trailer, sizeof(trailer));
    if (status == PQW_OK) status = journal->sync(journal->context);
    return status;
}

static pqw_status read_exact(const pqw_journal *journal, uint8_t *buffer, size_t length, bool *complete)
{
    size_t total = 0;
    while (total < length) {
        size_t chunk = 0;
        pqw_status status = journal->read(journal->context, buffer + total, length - total, &chunk);
        if (status != PQW_OK) {
            return status;
        }
        if (chunk == 0) {
            break;
        }
        total += chunk;
    }
    *complete = total == length;
    return PQW_OK;
}

static pqw_status read_header(const pqw_journal *journal, record_header *header, bool *complete)
{
    uint8_t bytes[PQW_RECORD_HEADER_SIZE];
    pqw_status status = read_exact(journal, bytes, sizeof(bytes), complete);
    if (status == PQW_OK && *complete) {
        header->kind = bytes[0];
        header->length = pqw_load_le32(bytes + 1);
        header->aux = pqw_load_le32(bytes + 5);
    }
    return status;
}

static uint32_t header_crc(const record_header *header)
{
    uint8_t bytes[PQW_RECORD_HEADER_SIZE];
    bytes[0] = header->kind;
    pqw_store_le32(bytes + 1, header->length);
    pqw_store_le32(bytes + 5, header->aux);
    return pqw_crc32_update(0, bytes, sizeof(bytes));
}

static pqw_status counted_write(counted_sink *out, const uint8_t *data, size_t length)
{
    if (length == 0) {
        return PQW_OK;
    }
    out->written += length;
    return out->sink->write(out->sink->context, data, length);
}

static pqw_status stream_payload(const pqw_journal *journal, size_t length, uint8_t *scratch, size_t scratch_size,
                                 uint32_t *crc, counted_sink *out, bool *complete)
{
    while (length > 0) {
        size_t chunk = length < scratch_size ? length : scratch_size;
        pqw_status status = read_exact(journal, scratch, chunk, complete);
        if (status != PQW_OK || !*complete) {
            return status;
        }
        if (crc) {
            *crc = pqw_crc32_update(*crc, scratch, chunk);
        }
        if (out) {
            status = counted_write(out, scratch, chunk);
            if (status != PQW_OK) {
                return status;
            }
        }
        length -= chunk;
    }
    *complete = true;
    return PQW_OK;
}

static pqw_status verify_record(const pqw_journal *journal, const record_header *header,
                                uint8_t *scratch, size_t scratch_size, bool *valid)
{
    uint32_t crc = header_crc(header);
    bool complete = false;
    pqw_status status = stream_payload(journal, header->length, scratch, scratch_size, &crc, NULL, &complete);
    if (status != PQW_OK || !complete) {
        *valid = false;
        return status;
    }
    uint8_t trailer[4];
    status = read_exact(journal, trailer, sizeof(trailer), &complete);
    *valid = status == PQW_OK && complete && pqw_load_le32(trailer) == crc;
    return status;
}

static pqw_status summarize(const pqw_journal *journal, uint8_t *scratch, size_t scratch_size, journal_summary *summary)
{
    memset(summary, 0, sizeof(*summary));
    pqw_status status = journal->rewind(journal->context);
    if (status != PQW_OK) {
        return status;
    }
    record_header header;
    bool complete = false;
    bool valid = false;
    status = read_header(journal, &header, &complete);
    if (status != PQW_OK) {
        return status;
    }
    if (!complete || header.kind != PQW_RECORD_SCHEMA) {
        return PQW_ERR_CORRUPT;
    }
    status = verify_record(journal, &header, scratch, scratch_size, &valid);
    if (status != PQW_OK) {
        return status;
    }
    if (!valid) {
        return PQW_ERR_CORRUPT;
    }
    summary->column_count = header.aux;

    for (;;) {
        status = read_header(journal, &header, &complete);
        if (status != PQW_OK) {
            return status;
        }
        if (!complete || header.kind != PQW_RECORD_ROW_GROUP) {
            return PQW_OK;
        }
        status = verify_record(journal, &header, scratch, scratch_size, &valid);
        if (status != PQW_OK) {
            return status;
        }
        if (!valid) {
            return PQW_OK;
        }
        summary->row_groups++;
        summary->rows += header.aux;
    }
}

pqw_status pqw_journal_committed_rows(const pqw_journal *journal, uint8_t *scratch, size_t scratch_size, uint64_t *rows)
{
    if (!journal || !journal->rewind || !journal->read || !scratch || scratch_size < PQW_MIN_RECOVERY_SCRATCH || !rows) {
        return PQW_ERR_ARGUMENT;
    }
    journal_summary summary;
    pqw_status status = summarize(journal, scratch, scratch_size, &summary);
    if (status == PQW_OK) {
        *rows = summary.rows;
    }
    return status;
}

static pqw_status skip_bytes(const pqw_journal *journal, size_t length, uint8_t *scratch, size_t scratch_size)
{
    bool complete = false;
    pqw_status status = stream_payload(journal, length, scratch, scratch_size, NULL, NULL, &complete);
    return status != PQW_OK ? status : complete ? PQW_OK : PQW_ERR_CORRUPT;
}

static pqw_status emit_piece(counted_sink *out, pqw_thrift *thrift)
{
    if (!pqw_thrift_ok(thrift)) {
        return PQW_ERR_MEMORY;
    }
    pqw_status status = counted_write(out, thrift->data, thrift->length);
    pqw_thrift_restart_output(thrift);
    return status;
}

pqw_status pqw_footer_write(const pqw_sink *data, const pqw_journal *journal, uint8_t *scratch, size_t scratch_size)
{
    if (!data || !journal || !scratch || scratch_size < PQW_MIN_RECOVERY_SCRATCH) {
        return PQW_ERR_ARGUMENT;
    }
    journal_summary summary;
    pqw_status status = summarize(journal, scratch, scratch_size, &summary);
    if (status != PQW_OK) {
        return status;
    }

    status = journal->rewind(journal->context);
    if (status != PQW_OK) {
        return status;
    }
    record_header header;
    bool complete = false;
    status = read_header(journal, &header, &complete);
    if (status != PQW_OK) {
        return status;
    }
    if (!complete) {
        return PQW_ERR_CORRUPT;
    }

    uint8_t created_by_length = 0;
    char created_by[PQW_MAX_CREATED_BY + 1];
    status = read_exact(journal, &created_by_length, 1, &complete);
    if (status == PQW_OK && complete) {
        status = read_exact(journal, (uint8_t *)created_by, created_by_length, &complete);
    }
    if (status != PQW_OK) {
        return status;
    }
    if (!complete || created_by_length + 1u > header.length) {
        return PQW_ERR_CORRUPT;
    }
    created_by[created_by_length] = '\0';

    counted_sink out = { data, 0 };
    uint8_t piece[FOOTER_PIECE_CAPACITY];
    pqw_thrift thrift;
    pqw_thrift_init(&thrift, piece, sizeof(piece));

    pqw_thrift_struct_begin(&thrift);
    pqw_thrift_field_i32(&thrift, 1, 2);
    pqw_thrift_field_list_begin(&thrift, 2, PQW_TC_STRUCT, summary.column_count + 1);
    status = emit_piece(&out, &thrift);
    if (status != PQW_OK) {
        return status;
    }
    status = stream_payload(journal, header.length - 1u - created_by_length, scratch, scratch_size, NULL, &out, &complete);
    if (status != PQW_OK) {
        return status;
    }
    if (!complete) {
        return PQW_ERR_CORRUPT;
    }
    status = skip_bytes(journal, 4, scratch, scratch_size);
    if (status != PQW_OK) {
        return status;
    }

    pqw_thrift_field_i64(&thrift, 3, (int64_t)summary.rows);
    pqw_thrift_field_list_begin(&thrift, 4, PQW_TC_STRUCT, summary.row_groups);
    status = emit_piece(&out, &thrift);
    if (status != PQW_OK) {
        return status;
    }
    for (uint32_t group = 0; group < summary.row_groups; group++) {
        status = read_header(journal, &header, &complete);
        if (status == PQW_OK && !complete) status = PQW_ERR_CORRUPT;
        if (status == PQW_OK) {
            status = stream_payload(journal, header.length, scratch, scratch_size, NULL, &out, &complete);
            if (status == PQW_OK && !complete) status = PQW_ERR_CORRUPT;
        }
        if (status == PQW_OK) status = skip_bytes(journal, 4, scratch, scratch_size);
        if (status != PQW_OK) {
            return status;
        }
    }

    pqw_thrift_field_string(&thrift, 6, created_by);
    pqw_thrift_field_list_begin(&thrift, 7, PQW_TC_STRUCT, summary.column_count);
    status = emit_piece(&out, &thrift);
    if (status != PQW_OK) {
        return status;
    }
    for (uint32_t column = 0; column < summary.column_count; column++) {
        pqw_thrift_struct_begin(&thrift);
        pqw_thrift_field_struct_begin(&thrift, 1);
        pqw_thrift_struct_end(&thrift);
        pqw_thrift_struct_end(&thrift);
        status = emit_piece(&out, &thrift);
        if (status != PQW_OK) {
            return status;
        }
    }
    pqw_thrift_struct_end(&thrift);
    status = emit_piece(&out, &thrift);
    if (status != PQW_OK) {
        return status;
    }
    if (out.written > UINT32_MAX) {
        return PQW_ERR_MEMORY;
    }

    uint8_t tail[8];
    pqw_store_le32(tail, (uint32_t)out.written);
    memcpy(tail + 4, "PAR1", 4);
    status = data->write(data->context, tail, sizeof(tail));
    if (status == PQW_OK) {
        status = data->sync(data->context);
    }
    return status;
}
