#include "pqw_ring.h"

#include <string.h>

#include "esp_partition.h"
#include "pqw_crc32.h"

#define MEMORY_ALIGNMENT 8u
#define SECTOR_BYTES 4096u
#define PROGRAM_PAGE_BYTES 256u
#define HEADER_MAGIC "PQWRING2"
#define HEADER_MAGIC_BYTES 8u
#define HEADER_SEQUENCE_OFFSET 8u
#define HEADER_SEGMENT_OFFSET 12u
#define HEADER_CRC_OFFSET 16u
#define HEADER_SIGNED_BYTES 16u
#define HEADER_FIXED_BYTES 20u
#define FINAL_SLOT_OFFSET 24u
#define FINAL_SLOT_BYTES 12u
#define FINAL_SLOT_CRC_OFFSET 8u
#define FINAL_SLOTS 4u
#define HEADER_BYTES (FINAL_SLOT_OFFSET + FINAL_SLOTS * FINAL_SLOT_BYTES)
#define DATA_OFFSET SECTOR_BYTES
#define SIZE_DISCARDED UINT64_C(0)
#define ROTATION_CHECK_ROWS 256u
#define SCAN_BLOCK_BYTES 256u
#define MIN_SEGMENTS 2u
#define NO_SEGMENT UINT32_MAX

struct pqw_ring {
    pqw_ring_config config;
    pqw_config writer_config;
    pqw_writer *writer;
    uint8_t *writer_memory;
    size_t writer_memory_size;
    const esp_partition_t *partition;
    uint32_t segment_count;
    uint32_t segment_index;
    uint32_t sequence;
    uint64_t segment_base;
    uint64_t data_capacity;
    uint64_t data_limit;
    uint64_t data_position;
    uint64_t journal_base;
    uint64_t journal_position;
    uint64_t journal_read_position;
    size_t journal_reserve_bytes;
    uint64_t file_rows;
    uint32_t next_index;
    uint32_t next_sequence;
    bool started;
    uint32_t files_closed;
    uint32_t files_recovered;
    uint32_t files_discarded;
    uint64_t rows_recovered;
    uint64_t rows_closed;
    bool open;
};

static size_t align_memory(size_t value)
{
    return (value + MEMORY_ALIGNMENT - 1u) & ~(size_t)(MEMORY_ALIGNMENT - 1u);
}

static pqw_status from_esp(esp_err_t err)
{
    return err == ESP_OK ? PQW_OK : PQW_ERR_IO;
}

static pqw_status ring_data_write(void *context, const uint8_t *data, size_t length)
{
    struct pqw_ring *ring = context;
    if (length > ring->data_capacity - ring->data_position) {
        return PQW_ERR_MEMORY;
    }
    size_t offset = (size_t)(ring->segment_base + DATA_OFFSET + ring->data_position);
    pqw_status status = from_esp(esp_partition_write(ring->partition, offset, data, length));
    if (status == PQW_OK) {
        ring->data_position += length;
    }
    return status;
}

static pqw_status ring_sync(void *context)
{
    (void)context;
    return PQW_OK;
}

static pqw_status ring_journal_write(void *context, const uint8_t *data, size_t length)
{
    struct pqw_ring *ring = context;
    if (length > ring->config.journal_bytes - ring->journal_position) {
        return PQW_ERR_MEMORY;
    }
    size_t offset = (size_t)(ring->journal_base + ring->journal_position);
    pqw_status status = from_esp(esp_partition_write(ring->partition, offset, data, length));
    if (status == PQW_OK) {
        ring->journal_position += length;
    }
    return status;
}

static pqw_status ring_journal_rewind(void *context)
{
    struct pqw_ring *ring = context;
    ring->journal_read_position = 0;
    return PQW_OK;
}

static pqw_status ring_journal_read(void *context, uint8_t *data, size_t capacity, size_t *length)
{
    struct pqw_ring *ring = context;
    uint64_t remaining = ring->config.journal_bytes - ring->journal_read_position;
    size_t count = remaining < capacity ? (size_t)remaining : capacity;
    if (count > 0) {
        size_t offset = (size_t)(ring->journal_base + ring->journal_read_position);
        pqw_status status = from_esp(esp_partition_read(ring->partition, offset, data, count));
        if (status != PQW_OK) {
            return status;
        }
    }
    ring->journal_read_position += count;
    *length = count;
    return PQW_OK;
}

static pqw_config writer_config_for(const pqw_ring_config *config, struct pqw_ring *ring)
{
    return (pqw_config){
        .columns = config->columns,
        .column_count = config->column_count,
        .page_capacity = config->page_capacity,
        .max_rows_per_group = config->max_rows_per_group,
        .row_groups_per_sync = config->row_groups_per_sync,
        .created_by = config->created_by,
        .data = { .context = ring, .write = ring_data_write, .sync = ring_sync },
        .journal = { .context = ring, .write = ring_journal_write, .sync = ring_sync, .rewind = ring_journal_rewind, .read = ring_journal_read },
    };
}

static uint64_t data_area_bytes(const pqw_ring_config *config)
{
    return (uint64_t)config->segment_bytes - DATA_OFFSET - config->journal_bytes;
}

static bool config_valid(const pqw_ring_config *config)
{
    if (!config || !config->partition_label || config->segment_bytes == 0 || config->journal_bytes == 0) {
        return false;
    }
    if (config->segment_bytes % SECTOR_BYTES != 0 || config->journal_bytes % SECTOR_BYTES != 0) {
        return false;
    }
    return config->segment_bytes > DATA_OFFSET + 2u * (uint64_t)config->journal_bytes;
}

size_t pqw_ring_memory_size(const pqw_ring_config *config)
{
    if (!config_valid(config)) {
        return 0;
    }
    pqw_config writer = writer_config_for(config, NULL);
    size_t required = pqw_memory_size(&writer);
    return required ? align_memory(sizeof(struct pqw_ring)) + required : 0;
}

static bool slot_is_erased(const uint8_t *slot)
{
    for (size_t i = 0; i < FINAL_SLOT_BYTES; i++) {
        if (slot[i] != 0xFFu) {
            return false;
        }
    }
    return true;
}

static pqw_status read_header(const esp_partition_t *partition, uint64_t base, pqw_ring_segment_info *info)
{
    uint8_t header[HEADER_BYTES];
    *info = (pqw_ring_segment_info){ .valid = false };
    pqw_status status = from_esp(esp_partition_read(partition, (size_t)base, header, sizeof(header)));
    if (status != PQW_OK) {
        return status;
    }
    if (memcmp(header, HEADER_MAGIC, HEADER_MAGIC_BYTES) != 0) {
        return PQW_OK;
    }
    uint32_t stored_crc;
    memcpy(&stored_crc, header + HEADER_CRC_OFFSET, sizeof(stored_crc));
    if (pqw_crc32_update(0, header, HEADER_SIGNED_BYTES) != stored_crc) {
        return PQW_OK;
    }
    memcpy(&info->sequence, header + HEADER_SEQUENCE_OFFSET, sizeof(info->sequence));
    memcpy(&info->segment_bytes, header + HEADER_SEGMENT_OFFSET, sizeof(info->segment_bytes));
    info->valid = true;
    info->file_offset = base + DATA_OFFSET;
    for (size_t i = 0; i < FINAL_SLOTS; i++) {
        const uint8_t *slot = header + FINAL_SLOT_OFFSET + i * FINAL_SLOT_BYTES;
        uint32_t slot_crc;
        memcpy(&slot_crc, slot + FINAL_SLOT_CRC_OFFSET, sizeof(slot_crc));
        if (!slot_is_erased(slot) && pqw_crc32_update(0, slot, FINAL_SLOT_CRC_OFFSET) == slot_crc) {
            memcpy(&info->file_size, slot, sizeof(info->file_size));
            info->finalized = true;
            return PQW_OK;
        }
    }
    return PQW_OK;
}

static void select_segment(struct pqw_ring *ring, uint32_t index)
{
    ring->segment_index = index;
    ring->segment_base = (uint64_t)index * ring->config.segment_bytes;
    ring->data_capacity = data_area_bytes(&ring->config);
    ring->data_limit = ring->data_capacity - ring->config.journal_bytes;
    ring->journal_base = ring->segment_base + ring->config.segment_bytes - ring->config.journal_bytes;
    ring->data_position = 0;
    ring->journal_position = 0;
    ring->journal_read_position = 0;
}

static pqw_status write_final_size(struct pqw_ring *ring, uint64_t size)
{
    uint8_t slots[FINAL_SLOTS * FINAL_SLOT_BYTES];
    size_t base = (size_t)ring->segment_base + FINAL_SLOT_OFFSET;
    pqw_status status = from_esp(esp_partition_read(ring->partition, base, slots, sizeof(slots)));
    if (status != PQW_OK) {
        return status;
    }
    for (size_t i = 0; i < FINAL_SLOTS; i++) {
        if (slot_is_erased(slots + i * FINAL_SLOT_BYTES)) {
            uint8_t slot[FINAL_SLOT_BYTES];
            memcpy(slot, &size, sizeof(size));
            uint32_t crc = pqw_crc32_update(0, slot, FINAL_SLOT_CRC_OFFSET);
            memcpy(slot + FINAL_SLOT_CRC_OFFSET, &crc, sizeof(crc));
            return from_esp(esp_partition_write(ring->partition, base + i * FINAL_SLOT_BYTES, slot, sizeof(slot)));
        }
    }
    return PQW_ERR_IO;
}

static pqw_status find_data_tail(struct pqw_ring *ring, uint64_t *tail)
{
    uint8_t block[SCAN_BLOCK_BYTES];
    uint64_t end = ring->data_capacity;
    while (end > 0) {
        uint64_t length = end < sizeof(block) ? end : sizeof(block);
        uint64_t start = end - length;
        pqw_status status = from_esp(esp_partition_read(ring->partition, (size_t)(ring->segment_base + DATA_OFFSET + start), block, (size_t)length));
        if (status != PQW_OK) {
            return status;
        }
        for (uint64_t i = length; i > 0; i--) {
            if (block[i - 1u] != 0xFFu) {
                *tail = start + i;
                return PQW_OK;
            }
        }
        end = start;
    }
    *tail = 0;
    return PQW_OK;
}

static pqw_status recover_segment(struct pqw_ring *ring, uint32_t index)
{
    select_segment(ring, index);
    pqw_journal journal = ring->writer_config.journal;
    uint64_t rows = 0;
    pqw_status status = pqw_journal_committed_rows(&journal, ring->writer_memory, ring->writer_memory_size, &rows);
    if (status == PQW_ERR_CORRUPT || (status == PQW_OK && rows == 0)) {
        ring->files_discarded++;
        return write_final_size(ring, SIZE_DISCARDED);
    }
    if (status != PQW_OK) {
        return status;
    }
    uint64_t tail = 0;
    status = find_data_tail(ring, &tail);
    if (status != PQW_OK) {
        return status;
    }
    ring->data_position = (tail + PROGRAM_PAGE_BYTES - 1u) & ~(uint64_t)(PROGRAM_PAGE_BYTES - 1u);
    status = pqw_recover(&ring->writer_config.data, &journal, ring->writer_memory, ring->writer_memory_size);
    if (status == PQW_ERR_MEMORY) {
        ring->files_discarded++;
        return write_final_size(ring, SIZE_DISCARDED);
    }
    if (status != PQW_OK) {
        return status;
    }
    ring->files_recovered++;
    ring->rows_recovered += rows;
    return write_final_size(ring, ring->data_position);
}

static pqw_status start_pending_segment(struct pqw_ring *ring)
{
    uint32_t sequence = ring->next_sequence;
    select_segment(ring, ring->next_index);
    ring->sequence = sequence;
    ring->file_rows = 0;
    pqw_status status = from_esp(esp_partition_erase_range(ring->partition, (size_t)ring->segment_base, ring->config.segment_bytes));
    if (status != PQW_OK) {
        return status;
    }
    uint8_t header[HEADER_FIXED_BYTES];
    memcpy(header, HEADER_MAGIC, HEADER_MAGIC_BYTES);
    memcpy(header + HEADER_SEQUENCE_OFFSET, &sequence, sizeof(sequence));
    memcpy(header + HEADER_SEGMENT_OFFSET, &ring->config.segment_bytes, sizeof(ring->config.segment_bytes));
    uint32_t crc = pqw_crc32_update(0, header, HEADER_SIGNED_BYTES);
    memcpy(header + HEADER_CRC_OFFSET, &crc, sizeof(crc));
    status = from_esp(esp_partition_write(ring->partition, (size_t)ring->segment_base, header, sizeof(header)));
    if (status != PQW_OK) {
        return status;
    }
    status = pqw_open(&ring->writer, &ring->writer_config, ring->writer_memory, ring->writer_memory_size);
    if (status == PQW_OK) {
        ring->started = true;
        ring->next_index = (ring->segment_index + 1u) % ring->segment_count;
        ring->next_sequence = sequence + 1u;
    }
    return status;
}

static pqw_status finish_segment(struct pqw_ring *ring)
{
    if (!ring->started) {
        return PQW_OK;
    }
    ring->started = false;
    pqw_writer *writer = ring->writer;
    ring->writer = NULL;
    if (ring->file_rows == 0) {
        return write_final_size(ring, SIZE_DISCARDED);
    }
    pqw_status status = pqw_close(writer);
    if (status != PQW_OK) {
        return status;
    }
    ring->rows_closed += pqw_get_stats(writer).rows_committed;
    ring->files_closed++;
    return write_final_size(ring, ring->data_position);
}

pqw_status pqw_ring_rotate(pqw_ring *ring)
{
    if (!ring || !ring->open) {
        return PQW_ERR_STATE;
    }
    pqw_status status = finish_segment(ring);
    if (status != PQW_OK) {
        ring->open = false;
    }
    return status;
}

pqw_status pqw_ring_open(pqw_ring **out, const pqw_ring_config *config, void *memory, size_t memory_size)
{
    size_t required = pqw_ring_memory_size(config);
    if (!out || !memory || ((uintptr_t)memory % MEMORY_ALIGNMENT) != 0 || required == 0) {
        return PQW_ERR_ARGUMENT;
    }
    if (memory_size < required) {
        return PQW_ERR_MEMORY;
    }
    const esp_partition_t *partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, config->partition_label);
    if (!partition || partition->size / config->segment_bytes < MIN_SEGMENTS) {
        return PQW_ERR_ARGUMENT;
    }
    struct pqw_ring *ring = memory;
    memset(ring, 0, sizeof(*ring));
    ring->config = *config;
    ring->partition = partition;
    ring->segment_count = partition->size / config->segment_bytes;
    ring->writer_memory = (uint8_t *)memory + align_memory(sizeof(struct pqw_ring));
    ring->writer_memory_size = required - align_memory(sizeof(struct pqw_ring));
    ring->writer_config = writer_config_for(config, ring);

    ring->journal_reserve_bytes = pqw_journal_record_bytes(&ring->writer_config) * config->row_groups_per_sync;

    uint32_t newest = NO_SEGMENT;
    uint32_t newest_sequence = 0;
    for (uint32_t index = 0; index < ring->segment_count; index++) {
        pqw_ring_segment_info info;
        pqw_status status = read_header(partition, (uint64_t)index * config->segment_bytes, &info);
        if (status != PQW_OK) {
            return status;
        }
        if (!info.valid) {
            continue;
        }
        if (info.segment_bytes != config->segment_bytes) {
            return PQW_ERR_ARGUMENT;
        }
        if (!info.finalized) {
            status = recover_segment(ring, index);
            if (status != PQW_OK) {
                return status;
            }
        }
        if (newest == NO_SEGMENT || info.sequence > newest_sequence) {
            newest = index;
            newest_sequence = info.sequence;
        }
    }
    ring->next_index = newest == NO_SEGMENT ? 0u : (newest + 1u) % ring->segment_count;
    ring->next_sequence = newest == NO_SEGMENT ? 0u : newest_sequence + 1u;
    ring->open = true;
    *out = ring;
    return PQW_OK;
}

static bool segment_is_full(const struct pqw_ring *ring, const pqw_value *rows, const uint8_t *present, size_t row_count)
{
    if (ring->file_rows == 0) {
        return false;
    }
    uint64_t data_used = pqw_get_stats(ring->writer).bytes_written;
    if (data_used + pqw_worst_bytes_after(ring->writer, rows, present, row_count) > ring->data_limit) {
        return true;
    }
    return ring->journal_position + ring->journal_reserve_bytes > ring->config.journal_bytes;
}

static pqw_status write_rows(struct pqw_ring *ring, const pqw_value *rows, const uint8_t *present, size_t row_count)
{
    if (!ring || !ring->open) {
        return PQW_ERR_STATE;
    }
    size_t columns = ring->config.column_count;
    while (row_count > 0) {
        size_t batch = row_count < ROTATION_CHECK_ROWS ? row_count : ROTATION_CHECK_ROWS;
        if (ring->started && segment_is_full(ring, rows, present, batch)) {
            pqw_status rotated = pqw_ring_rotate(ring);
            if (rotated != PQW_OK) {
                return rotated;
            }
        }
        if (!ring->started) {
            pqw_status started = start_pending_segment(ring);
            if (started != PQW_OK) {
                ring->open = false;
                return started;
            }
        }
        pqw_status status = present ? pqw_write_rows_nullable(ring->writer, rows, present, batch)
                                    : pqw_write_rows(ring->writer, rows, batch);
        if (status != PQW_OK) {
            return status;
        }
        ring->file_rows += batch;
        rows += batch * columns;
        if (present) {
            present += batch * columns;
        }
        row_count -= batch;
    }
    return PQW_OK;
}

pqw_status pqw_ring_write_rows(pqw_ring *ring, const pqw_value *rows, size_t row_count)
{
    if (!rows && row_count > 0) {
        return PQW_ERR_ARGUMENT;
    }
    return write_rows(ring, rows, NULL, row_count);
}

pqw_status pqw_ring_write_rows_nullable(pqw_ring *ring, const pqw_value *rows, const uint8_t *present, size_t row_count)
{
    if ((!rows || !present) && row_count > 0) {
        return PQW_ERR_ARGUMENT;
    }
    return write_rows(ring, rows, present, row_count);
}

pqw_status pqw_ring_flush(pqw_ring *ring)
{
    if (!ring || !ring->open) {
        return PQW_ERR_STATE;
    }
    return ring->started ? pqw_flush_row_group(ring->writer) : PQW_OK;
}

pqw_status pqw_ring_close(pqw_ring *ring)
{
    if (!ring || !ring->open) {
        return PQW_ERR_STATE;
    }
    ring->open = false;
    return finish_segment(ring);
}

void pqw_ring_abandon(pqw_ring *ring)
{
    if (ring) {
        ring->open = false;
    }
}

pqw_ring_stats pqw_ring_get_stats(const pqw_ring *ring)
{
    pqw_ring_stats stats = { 0 };
    if (ring) {
        pqw_stats writer = pqw_get_stats(ring->writer);
        stats.current_sequence = ring->sequence;
        stats.segment_count = ring->segment_count;
        stats.files_closed = ring->files_closed;
        stats.files_recovered = ring->files_recovered;
        stats.files_discarded = ring->files_discarded;
        stats.rows_recovered = ring->rows_recovered;
        stats.rows_closed = ring->rows_closed;
        stats.rows_committed_current = writer.rows_committed;
        stats.rows_buffered_current = writer.rows_buffered;
        stats.segment_index = ring->segment_index;
        stats.data_position = ring->data_position;
        stats.journal_position = ring->journal_position;
    }
    return stats;
}

pqw_status pqw_ring_segment_at(const char *partition_label, uint32_t segment_bytes, uint32_t index, pqw_ring_segment_info *info)
{
    if (!partition_label || !info || segment_bytes == 0) {
        return PQW_ERR_ARGUMENT;
    }
    const esp_partition_t *partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, partition_label);
    if (!partition || (uint64_t)index * segment_bytes + segment_bytes > partition->size) {
        return PQW_ERR_ARGUMENT;
    }
    return read_header(partition, (uint64_t)index * segment_bytes, info);
}

pqw_status pqw_ring_find_segment_bytes(const char *partition_label, uint32_t *segment_bytes)
{
    if (!partition_label || !segment_bytes) {
        return PQW_ERR_ARGUMENT;
    }
    const esp_partition_t *partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, partition_label);
    if (!partition) {
        return PQW_ERR_ARGUMENT;
    }
    for (uint32_t offset = 0; offset < partition->size; offset += SECTOR_BYTES) {
        pqw_ring_segment_info info;
        pqw_status status = read_header(partition, offset, &info);
        if (status != PQW_OK) {
            return status;
        }
        if (info.valid) {
            *segment_bytes = info.segment_bytes;
            return PQW_OK;
        }
    }
    return PQW_ERR_STATE;
}

pqw_status pqw_ring_list(const char *partition_label, uint32_t segment_bytes, pqw_ring_segment_info *files, size_t capacity, size_t *count)
{
    if (!partition_label || !files || !count || segment_bytes == 0) {
        return PQW_ERR_ARGUMENT;
    }
    size_t found = 0;
    for (uint32_t index = 0;; index++) {
        pqw_ring_segment_info info;
        pqw_status status = pqw_ring_segment_at(partition_label, segment_bytes, index, &info);
        if (status == PQW_ERR_ARGUMENT) {
            break;
        }
        if (status != PQW_OK) {
            return status;
        }
        if (!info.valid || !info.finalized || info.file_size == 0) {
            continue;
        }
        if (found == capacity) {
            return PQW_ERR_MEMORY;
        }
        size_t position = found++;
        while (position > 0 && files[position - 1u].sequence > info.sequence) {
            files[position] = files[position - 1u];
            position--;
        }
        files[position] = info;
    }
    *count = found;
    return PQW_OK;
}

pqw_status pqw_ring_erase(const char *partition_label)
{
    if (!partition_label) {
        return PQW_ERR_ARGUMENT;
    }
    const esp_partition_t *partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, partition_label);
    return partition ? from_esp(esp_partition_erase_range(partition, 0, partition->size)) : PQW_ERR_ARGUMENT;
}
