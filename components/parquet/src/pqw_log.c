#include "pqw_log.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "pqw_posix.h"

#define MEMORY_ALIGNMENT 8u
#define PATH_CAPACITY 128u
#define SEQUENCE_DIGITS 8u
#define DATA_SUFFIX ".parquet"
#define JOURNAL_SUFFIX ".pqj"
#define ROTATION_CHECK_ROWS 256u
#define NO_SEQUENCE UINT32_MAX

struct pqw_log {
    pqw_log_config config;
    pqw_config writer_config;
    pqw_writer *writer;
    uint8_t *writer_memory;
    size_t writer_memory_size;
    int data_fd;
    int journal_fd;
    uint64_t file_rows;
    uint32_t sequence;
    uint32_t oldest;
    uint32_t file_count;
    uint32_t files_closed;
    uint32_t files_recovered;
    uint32_t files_discarded;
    uint32_t files_deleted;
    uint64_t rows_recovered;
    uint64_t rows_closed;
    bool open;
};

typedef struct {
    uint32_t lowest;
    uint32_t highest;
    uint32_t data_files;
    uint32_t unfinished;
} directory_scan;

static size_t align_memory(size_t value)
{
    return (value + MEMORY_ALIGNMENT - 1u) & ~(size_t)(MEMORY_ALIGNMENT - 1u);
}

static bool make_path(const pqw_log_config *config, uint32_t sequence, const char *suffix, char *path)
{
    int length = snprintf(path, PATH_CAPACITY, "%s/%s_%08u%s", config->directory, config->prefix, (unsigned)sequence, suffix);
    return length > 0 && length < (int)PATH_CAPACITY;
}

static pqw_config writer_config_for(const pqw_log_config *config, int *data_fd, int *journal_fd)
{
    return (pqw_config){
        .columns = config->columns,
        .column_count = config->column_count,
        .page_capacity = config->page_capacity,
        .max_rows_per_group = config->max_rows_per_group,
        .row_groups_per_sync = config->row_groups_per_sync,
        .created_by = config->created_by,
        .data = pqw_posix_sink(data_fd),
        .journal = pqw_posix_journal(journal_fd),
    };
}

static bool config_valid(const pqw_log_config *config)
{
    return config && config->directory && config->prefix && config->prefix[0] != '\0'
        && (config->max_file_bytes > 0 || config->max_file_rows > 0);
}

size_t pqw_log_memory_size(const pqw_log_config *config)
{
    if (!config_valid(config)) {
        return 0;
    }
    int data_fd = -1;
    int journal_fd = -1;
    pqw_config writer = writer_config_for(config, &data_fd, &journal_fd);
    size_t required = pqw_memory_size(&writer);
    return required ? align_memory(sizeof(struct pqw_log)) + required : 0;
}

static bool parse_sequence(const char *name, const pqw_log_config *config, const char *suffix, uint32_t *sequence)
{
    size_t prefix_length = strlen(config->prefix);
    size_t suffix_length = strlen(suffix);
    if (strlen(name) != prefix_length + 1u + SEQUENCE_DIGITS + suffix_length) {
        return false;
    }
    if (strncmp(name, config->prefix, prefix_length) != 0 || name[prefix_length] != '_') {
        return false;
    }
    const char *digits = name + prefix_length + 1u;
    if (strcmp(digits + SEQUENCE_DIGITS, suffix) != 0) {
        return false;
    }
    uint32_t value = 0;
    for (unsigned i = 0; i < SEQUENCE_DIGITS; i++) {
        if (digits[i] < '0' || digits[i] > '9') {
            return false;
        }
        value = value * 10u + (uint32_t)(digits[i] - '0');
    }
    *sequence = value;
    return true;
}

static pqw_status scan_directory(const pqw_log_config *config, directory_scan *scan)
{
    *scan = (directory_scan){ .lowest = NO_SEQUENCE, .highest = 0, .data_files = 0, .unfinished = NO_SEQUENCE };
    DIR *directory = opendir(config->directory);
    if (!directory) {
        return PQW_ERR_IO;
    }
    struct dirent *entry;
    while ((entry = readdir(directory)) != NULL) {
        uint32_t sequence;
        if (parse_sequence(entry->d_name, config, DATA_SUFFIX, &sequence)) {
            scan->data_files++;
            if (sequence < scan->lowest) scan->lowest = sequence;
            if (sequence > scan->highest) scan->highest = sequence;
        } else if (parse_sequence(entry->d_name, config, JOURNAL_SUFFIX, &sequence)) {
            scan->unfinished = sequence;
            if (sequence > scan->highest) scan->highest = sequence;
        }
    }
    closedir(directory);
    return PQW_OK;
}

static pqw_status discard_file(struct pqw_log *log, uint32_t sequence)
{
    char data_path[PATH_CAPACITY];
    char journal_path[PATH_CAPACITY];
    if (!make_path(&log->config, sequence, DATA_SUFFIX, data_path) || !make_path(&log->config, sequence, JOURNAL_SUFFIX, journal_path)) {
        return PQW_ERR_ARGUMENT;
    }
    remove(data_path);
    if (remove(journal_path) != 0) {
        return PQW_ERR_IO;
    }
    log->files_discarded++;
    return PQW_OK;
}

static pqw_status recover_file(struct pqw_log *log, uint32_t sequence)
{
    char data_path[PATH_CAPACITY];
    char journal_path[PATH_CAPACITY];
    if (!make_path(&log->config, sequence, DATA_SUFFIX, data_path) || !make_path(&log->config, sequence, JOURNAL_SUFFIX, journal_path)) {
        return PQW_ERR_ARGUMENT;
    }
    int journal_fd = open(journal_path, O_RDONLY);
    if (journal_fd < 0) {
        return PQW_ERR_IO;
    }
    pqw_journal journal = pqw_posix_journal(&journal_fd);
    uint64_t rows = 0;
    pqw_status status = pqw_journal_committed_rows(&journal, log->writer_memory, log->writer_memory_size, &rows);
    bool nothing_committed = status == PQW_ERR_CORRUPT || (status == PQW_OK && rows == 0);
    if (nothing_committed) {
        close(journal_fd);
        return discard_file(log, sequence);
    }
    if (status != PQW_OK) {
        close(journal_fd);
        return status;
    }
    int data_fd = open(data_path, O_WRONLY | O_APPEND);
    if (data_fd < 0) {
        close(journal_fd);
        return PQW_ERR_IO;
    }
    pqw_sink sink = pqw_posix_sink(&data_fd);
    status = pqw_recover(&sink, &journal, log->writer_memory, log->writer_memory_size);
    close(data_fd);
    close(journal_fd);
    if (status != PQW_OK) {
        return status;
    }
    if (remove(journal_path) != 0) {
        return PQW_ERR_IO;
    }
    log->files_recovered++;
    log->rows_recovered += rows;
    return PQW_OK;
}

static pqw_status enforce_retention(struct pqw_log *log)
{
    if (log->config.max_files == 0) {
        return PQW_OK;
    }
    while (log->file_count > log->config.max_files && log->oldest < log->sequence) {
        char path[PATH_CAPACITY];
        if (!make_path(&log->config, log->oldest, DATA_SUFFIX, path)) {
            return PQW_ERR_ARGUMENT;
        }
        struct stat info;
        if (stat(path, &info) == 0) {
            if (remove(path) != 0) {
                return PQW_ERR_IO;
            }
            log->file_count--;
            log->files_deleted++;
        }
        log->oldest++;
    }
    return PQW_OK;
}

static pqw_status open_next_file(struct pqw_log *log)
{
    char data_path[PATH_CAPACITY];
    char journal_path[PATH_CAPACITY];
    if (!make_path(&log->config, log->sequence, DATA_SUFFIX, data_path) || !make_path(&log->config, log->sequence, JOURNAL_SUFFIX, journal_path)) {
        return PQW_ERR_ARGUMENT;
    }
    log->data_fd = open(data_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    log->journal_fd = open(journal_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (log->data_fd < 0 || log->journal_fd < 0) {
        return PQW_ERR_IO;
    }
    log->file_rows = 0;
    log->file_count++;
    return pqw_open(&log->writer, &log->writer_config, log->writer_memory, log->writer_memory_size);
}

static void close_descriptors(struct pqw_log *log)
{
    if (log->data_fd >= 0) close(log->data_fd);
    if (log->journal_fd >= 0) close(log->journal_fd);
    log->data_fd = -1;
    log->journal_fd = -1;
}

static pqw_status finish_current_file(struct pqw_log *log)
{
    char journal_path[PATH_CAPACITY];
    if (!make_path(&log->config, log->sequence, JOURNAL_SUFFIX, journal_path)) {
        return PQW_ERR_ARGUMENT;
    }
    if (log->file_rows == 0) {
        char data_path[PATH_CAPACITY];
        if (!make_path(&log->config, log->sequence, DATA_SUFFIX, data_path)) {
            return PQW_ERR_ARGUMENT;
        }
        close_descriptors(log);
        remove(data_path);
        log->file_count--;
        return remove(journal_path) == 0 ? PQW_OK : PQW_ERR_IO;
    }
    pqw_status status = pqw_close(log->writer);
    if (status != PQW_OK) {
        return status;
    }
    uint64_t rows = pqw_get_stats(log->writer).rows_committed;
    close_descriptors(log);
    if (remove(journal_path) != 0) {
        return PQW_ERR_IO;
    }
    log->files_closed++;
    log->rows_closed += rows;
    return PQW_OK;
}

pqw_status pqw_log_rotate(pqw_log *log)
{
    if (!log || !log->open) {
        return PQW_ERR_STATE;
    }
    pqw_status status = finish_current_file(log);
    if (status == PQW_OK) {
        log->sequence++;
        status = open_next_file(log);
    }
    if (status == PQW_OK) {
        status = enforce_retention(log);
    }
    if (status != PQW_OK) {
        log->open = false;
    }
    return status;
}

pqw_status pqw_log_open(pqw_log **out, const pqw_log_config *config, void *memory, size_t memory_size)
{
    size_t required = pqw_log_memory_size(config);
    if (!out || !memory || ((uintptr_t)memory % MEMORY_ALIGNMENT) != 0 || required == 0) {
        return PQW_ERR_ARGUMENT;
    }
    if (memory_size < required) {
        return PQW_ERR_MEMORY;
    }
    struct pqw_log *log = memory;
    memset(log, 0, sizeof(*log));
    log->config = *config;
    log->data_fd = -1;
    log->journal_fd = -1;
    log->writer_memory = (uint8_t *)memory + align_memory(sizeof(struct pqw_log));
    log->writer_memory_size = required - align_memory(sizeof(struct pqw_log));
    log->writer_config = writer_config_for(config, &log->data_fd, &log->journal_fd);

    directory_scan scan;
    pqw_status status = scan_directory(config, &scan);
    while (status == PQW_OK && scan.unfinished != NO_SEQUENCE) {
        status = recover_file(log, scan.unfinished);
        if (status == PQW_OK) {
            status = scan_directory(config, &scan);
        }
    }
    if (status != PQW_OK) {
        return status;
    }
    log->sequence = scan.data_files > 0 ? scan.highest + 1u : 0u;
    log->oldest = scan.data_files > 0 ? scan.lowest : 0u;
    log->file_count = scan.data_files;
    status = open_next_file(log);
    if (status == PQW_OK) {
        status = enforce_retention(log);
    }
    if (status != PQW_OK) {
        close_descriptors(log);
        return status;
    }
    log->open = true;
    *out = log;
    return PQW_OK;
}

static bool file_is_full(const struct pqw_log *log)
{
    if (log->config.max_file_rows > 0 && log->file_rows >= log->config.max_file_rows) {
        return true;
    }
    return log->config.max_file_bytes > 0 && pqw_get_stats(log->writer).bytes_written >= log->config.max_file_bytes;
}

static pqw_status write_rows(struct pqw_log *log, const pqw_value *rows, const uint8_t *present, size_t row_count)
{
    if (!log || !log->open) {
        return PQW_ERR_STATE;
    }
    size_t columns = log->config.column_count;
    while (row_count > 0) {
        size_t batch = row_count < ROTATION_CHECK_ROWS ? row_count : ROTATION_CHECK_ROWS;
        if (log->config.max_file_rows > 0 && batch > log->config.max_file_rows - log->file_rows) {
            batch = (size_t)(log->config.max_file_rows - log->file_rows);
        }
        pqw_status status = present ? pqw_write_rows_nullable(log->writer, rows, present, batch)
                                    : pqw_write_rows(log->writer, rows, batch);
        if (status != PQW_OK) {
            return status;
        }
        log->file_rows += batch;
        rows += batch * columns;
        if (present) {
            present += batch * columns;
        }
        row_count -= batch;
        if (file_is_full(log)) {
            status = pqw_log_rotate(log);
            if (status != PQW_OK) {
                return status;
            }
        }
    }
    return PQW_OK;
}

pqw_status pqw_log_write_rows(pqw_log *log, const pqw_value *rows, size_t row_count)
{
    if (!rows && row_count > 0) {
        return PQW_ERR_ARGUMENT;
    }
    return write_rows(log, rows, NULL, row_count);
}

pqw_status pqw_log_write_rows_nullable(pqw_log *log, const pqw_value *rows, const uint8_t *present, size_t row_count)
{
    if ((!rows || !present) && row_count > 0) {
        return PQW_ERR_ARGUMENT;
    }
    return write_rows(log, rows, present, row_count);
}

pqw_status pqw_log_flush(pqw_log *log)
{
    if (!log || !log->open) {
        return PQW_ERR_STATE;
    }
    return pqw_flush_row_group(log->writer);
}

pqw_status pqw_log_close(pqw_log *log)
{
    if (!log || !log->open) {
        return PQW_ERR_STATE;
    }
    log->open = false;
    pqw_status status = finish_current_file(log);
    close_descriptors(log);
    return status;
}

void pqw_log_abandon(pqw_log *log)
{
    if (log) {
        log->open = false;
        close_descriptors(log);
    }
}

pqw_log_stats pqw_log_get_stats(const pqw_log *log)
{
    pqw_log_stats stats = { 0 };
    if (log) {
        pqw_stats writer = pqw_get_stats(log->writer);
        stats.current_sequence = log->sequence;
        stats.oldest_sequence = log->oldest;
        stats.file_count = log->file_count;
        stats.files_closed = log->files_closed;
        stats.files_recovered = log->files_recovered;
        stats.files_discarded = log->files_discarded;
        stats.files_deleted = log->files_deleted;
        stats.rows_recovered = log->rows_recovered;
        stats.rows_closed = log->rows_closed;
        stats.rows_committed_current = writer.rows_committed;
        stats.rows_buffered_current = writer.rows_buffered;
    }
    return stats;
}
