#ifndef PQR_FLASH_H
#define PQR_FLASH_H

#include "esp_partition.h"
#include "pqr.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const uint8_t *data;
    size_t size;
    esp_partition_mmap_handle_t handle;
} pqr_flash_map;

pqr_status pqr_flash_map_file(const char *partition_label, const char *name, pqr_flash_map *map, pqr_source *source);
pqr_status pqr_flash_map_partition(const char *partition_label, pqr_flash_map *map, pqr_source *source);
pqr_status pqr_flash_map_range(const char *partition_label, uint64_t offset, uint64_t size, pqr_flash_map *map, pqr_source *source);
void pqr_flash_unmap(pqr_flash_map *map);

#ifdef __cplusplus
}
#endif

#endif
