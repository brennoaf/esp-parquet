#ifndef PQR_PARALLEL_H
#define PQR_PARALLEL_H

#include "pqr.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    size_t row_group;
    size_t column;
    unsigned worker;
    const pqr_batch *batch;
    const uint16_t *definition_levels;
    const uint16_t *repetition_levels;
    const void *values;
} pqr_parallel_batch;

typedef pqr_status (*pqr_parallel_callback)(void *context, const pqr_parallel_batch *batch);

typedef struct {
    pqr_parallel_callback on_batch;
    void *context;
    size_t batch_levels;
} pqr_parallel_config;

pqr_status pqr_read_parallel(const pqr_reader *reader, const pqr_parallel_config *config, size_t *peak_memory);

#ifdef __cplusplus
}
#endif

#endif
