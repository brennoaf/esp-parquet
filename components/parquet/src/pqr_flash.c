#include "pqr_flash.h"

#include <stdio.h>
#include <string.h>

#include "diskio_rawflash.h"
#include "ff.h"

#define CONTIGUOUS_TABLE_ITEMS 4u
#define LINK_MAP_ITEMS 8u
#define FIRST_DATA_CLUSTER 2u
#define VERIFY_BYTES 64u
#define INVALID_DRIVE 0xFFu
#define PARTITION_FILE_MAGIC "PQRFILE1"
#define PARTITION_HEADER_BYTES 16u
#define PARTITION_MAGIC_BYTES 8u

typedef struct {
    uint64_t offset;
    size_t size;
} file_extent;

static pqr_status locate_extent(FIL *file, file_extent *extent, uint8_t *head, size_t *head_length)
{
    UINT count = 0;
    if (f_read(file, head, VERIFY_BYTES, &count) != FR_OK) {
        return PQR_ERR_IO;
    }
    *head_length = count;
    DWORD table[LINK_MAP_ITEMS] = { LINK_MAP_ITEMS };
    file->cltbl = table;
    FRESULT result = f_lseek(file, CREATE_LINKMAP);
    file->cltbl = NULL;
    if (result == FR_NOT_ENOUGH_CORE || (result == FR_OK && table[0] != CONTIGUOUS_TABLE_ITEMS)) {
        return PQR_ERR_UNSUPPORTED;
    }
    if (result != FR_OK) {
        return PQR_ERR_IO;
    }
    const FATFS *volume = file->obj.fs;
    uint64_t sector = (uint64_t)volume->database + (uint64_t)(table[2] - FIRST_DATA_CLUSTER) * volume->csize;
    extent->offset = sector * FF_MAX_SS;
    extent->size = (size_t)f_size(file);
    return PQR_OK;
}

pqr_status pqr_flash_map_file(const char *partition_label, const char *name, pqr_flash_map *map, pqr_source *source)
{
    if (!partition_label || !name || !map || !source) {
        return PQR_ERR_ARGUMENT;
    }
    const esp_partition_t *partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY,
                                                                partition_label);
    if (!partition) {
        return PQR_ERR_ARGUMENT;
    }
    unsigned char drive = ff_diskio_get_pdrv_raw(partition);
    if (drive == INVALID_DRIVE) {
        return PQR_ERR_UNSUPPORTED;
    }
    char path[128];
    if (snprintf(path, sizeof(path), "%u:/%s", (unsigned)drive, name) >= (int)sizeof(path)) {
        return PQR_ERR_ARGUMENT;
    }
    FIL file;
    if (f_open(&file, path, FA_READ) != FR_OK) {
        return PQR_ERR_IO;
    }
    file_extent extent = { 0 };
    uint8_t head[VERIFY_BYTES];
    size_t head_length = 0;
    pqr_status status = locate_extent(&file, &extent, head, &head_length);
    f_close(&file);
    if (status != PQR_OK) {
        return status;
    }
    if (extent.size == 0 || extent.offset + extent.size > partition->size) {
        return PQR_ERR_FORMAT;
    }
    const void *mapped = NULL;
    esp_partition_mmap_handle_t handle = 0;
    if (esp_partition_mmap(partition, (size_t)extent.offset, extent.size, ESP_PARTITION_MMAP_DATA, &mapped, &handle) != ESP_OK) {
        return PQR_ERR_MEMORY;
    }
    if (memcmp(mapped, head, head_length) != 0) {
        esp_partition_munmap(handle);
        return PQR_ERR_FORMAT;
    }
    *map = (pqr_flash_map){ .data = mapped, .size = extent.size, .handle = handle };
    *source = pqr_memory_source(map->data, map->size);
    return PQR_OK;
}

pqr_status pqr_flash_map_partition(const char *partition_label, pqr_flash_map *map, pqr_source *source)
{
    if (!partition_label || !map || !source) {
        return PQR_ERR_ARGUMENT;
    }
    const esp_partition_t *partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY,
                                                                partition_label);
    if (!partition) {
        return PQR_ERR_ARGUMENT;
    }
    uint8_t header[PARTITION_HEADER_BYTES];
    if (esp_partition_read(partition, 0, header, sizeof(header)) != ESP_OK) {
        return PQR_ERR_IO;
    }
    if (memcmp(header, PARTITION_FILE_MAGIC, PARTITION_MAGIC_BYTES) != 0) {
        return PQR_ERR_FORMAT;
    }
    uint64_t size;
    memcpy(&size, header + PARTITION_MAGIC_BYTES, sizeof(size));
    if (size == 0 || size > partition->size - PARTITION_HEADER_BYTES) {
        return PQR_ERR_FORMAT;
    }
    const void *mapped = NULL;
    esp_partition_mmap_handle_t handle = 0;
    if (esp_partition_mmap(partition, PARTITION_HEADER_BYTES, (size_t)size, ESP_PARTITION_MMAP_DATA, &mapped, &handle) != ESP_OK) {
        return PQR_ERR_MEMORY;
    }
    *map = (pqr_flash_map){ .data = mapped, .size = (size_t)size, .handle = handle };
    *source = pqr_memory_source(map->data, map->size);
    return PQR_OK;
}

pqr_status pqr_flash_map_range(const char *partition_label, uint64_t offset, uint64_t size, pqr_flash_map *map, pqr_source *source)
{
    if (!partition_label || !map || !source || size == 0) {
        return PQR_ERR_ARGUMENT;
    }
    const esp_partition_t *partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY,
                                                                partition_label);
    if (!partition || offset > partition->size || size > partition->size - offset) {
        return PQR_ERR_ARGUMENT;
    }
    const void *mapped = NULL;
    esp_partition_mmap_handle_t handle = 0;
    if (esp_partition_mmap(partition, (size_t)offset, (size_t)size, ESP_PARTITION_MMAP_DATA, &mapped, &handle) != ESP_OK) {
        return PQR_ERR_MEMORY;
    }
    *map = (pqr_flash_map){ .data = mapped, .size = (size_t)size, .handle = handle };
    *source = pqr_memory_source(map->data, map->size);
    return PQR_OK;
}

void pqr_flash_unmap(pqr_flash_map *map)
{
    if (map && map->data) {
        esp_partition_munmap(map->handle);
        map->data = NULL;
        map->size = 0;
    }
}
