#include "pqr_parallel.h"

#include <stdatomic.h>

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "pqr_reader.h"

#define WORKER_STACK_BYTES 8192u
#define INTERNAL_CHUNK_LIMIT (96u * 1024u)
#define INTERNAL_CAPS (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
#define EXTERNAL_CAPS (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define VALUE_BYTES_PER_LEVEL (sizeof(pqr_bytes) * 2u)

typedef struct {
    const pqr_reader *reader;
    const pqr_parallel_config *config;
    atomic_size_t next_chunk;
    atomic_bool failed;
} shared_work;

typedef struct {
    shared_work *shared;
    unsigned index;
    uint16_t *definition_levels;
    uint16_t *repetition_levels;
    uint8_t *values;
    size_t peak_memory;
    pqr_status status;
    SemaphoreHandle_t finished;
} chunk_worker;

static void *allocate_chunk(size_t size)
{
    void *memory = size <= INTERNAL_CHUNK_LIMIT ? heap_caps_aligned_alloc(8, size, INTERNAL_CAPS) : NULL;
    return memory ? memory : heap_caps_aligned_alloc(8, size, EXTERNAL_CAPS);
}

static pqr_status read_chunk(chunk_worker *worker, size_t row_group, size_t column_index)
{
    const pqr_reader *reader = worker->shared->reader;
    const pqr_parallel_config *config = worker->shared->config;
    size_t required = 0;
    pqr_status status = pqr_column_memory_required(reader, row_group, column_index, &required);
    if (status != PQR_OK) {
        return status;
    }
    if (required > worker->peak_memory) {
        worker->peak_memory = required;
    }
    void *memory = allocate_chunk(required);
    if (!memory) {
        return PQR_ERR_MEMORY;
    }
    pqr_column *column = NULL;
    status = pqr_column_open(reader, row_group, column_index, memory, required, &column);
    while (status == PQR_OK) {
        pqr_batch batch;
        status = pqr_column_read(column, config->batch_levels, worker->definition_levels, worker->repetition_levels,
                                 worker->values, &batch);
        if (status != PQR_OK || batch.levels == 0) {
            break;
        }
        pqr_parallel_batch delivered = {
            .row_group = row_group,
            .column = column_index,
            .worker = worker->index,
            .batch = &batch,
            .definition_levels = worker->definition_levels,
            .repetition_levels = worker->repetition_levels,
            .values = worker->values,
        };
        status = config->on_batch(config->context, &delivered);
    }
    heap_caps_free(memory);
    return status;
}

static void drain_chunks(chunk_worker *worker)
{
    shared_work *shared = worker->shared;
    size_t groups = pqr_row_group_count(shared->reader);
    size_t total = groups * pqr_column_count(shared->reader);
    worker->status = PQR_OK;
    while (worker->status == PQR_OK && !atomic_load(&shared->failed)) {
        size_t chunk = atomic_fetch_add(&shared->next_chunk, 1);
        if (chunk >= total) {
            return;
        }
        worker->status = read_chunk(worker, chunk % groups, chunk / groups);
    }
    if (worker->status != PQR_OK) {
        atomic_store(&shared->failed, true);
    }
}

static void worker_task(void *context)
{
    chunk_worker *worker = context;
    drain_chunks(worker);
    xSemaphoreGive(worker->finished);
    vTaskDelete(NULL);
}

static bool worker_init(chunk_worker *worker, shared_work *shared, unsigned index, size_t batch_levels)
{
    *worker = (chunk_worker){ .shared = shared, .index = index };
    worker->definition_levels = heap_caps_malloc(batch_levels * sizeof(uint16_t), INTERNAL_CAPS);
    worker->repetition_levels = heap_caps_malloc(batch_levels * sizeof(uint16_t), INTERNAL_CAPS);
    worker->values = heap_caps_aligned_alloc(8, batch_levels * VALUE_BYTES_PER_LEVEL, INTERNAL_CAPS);
    return worker->definition_levels && worker->repetition_levels && worker->values;
}

static void worker_release(chunk_worker *worker)
{
    heap_caps_free(worker->definition_levels);
    heap_caps_free(worker->repetition_levels);
    heap_caps_free(worker->values);
}

pqr_status pqr_read_parallel(const pqr_reader *reader, const pqr_parallel_config *config, size_t *peak_memory)
{
    if (!reader || !config || !config->on_batch || config->batch_levels == 0) {
        return PQR_ERR_ARGUMENT;
    }
    if (!reader->source.map) {
        return PQR_ERR_UNSUPPORTED;
    }
    shared_work shared = { .reader = reader, .config = config };
    chunk_worker first;
    chunk_worker second;
    bool allocated = worker_init(&first, &shared, 0, config->batch_levels);
    allocated = worker_init(&second, &shared, 1, config->batch_levels) && allocated;
    SemaphoreHandle_t finished = xSemaphoreCreateBinary();
    pqr_status status = PQR_ERR_MEMORY;
    if (allocated && finished) {
        second.finished = finished;
        BaseType_t other_core = xPortGetCoreID() == 0 ? 1 : 0;
        if (xTaskCreatePinnedToCore(worker_task, "pqr_worker", WORKER_STACK_BYTES, &second, uxTaskPriorityGet(NULL), NULL,
                                    other_core) == pdPASS) {
            drain_chunks(&first);
            xSemaphoreTake(finished, portMAX_DELAY);
            status = first.status != PQR_OK ? first.status : second.status;
            if (peak_memory) {
                *peak_memory = first.peak_memory + second.peak_memory;
            }
        }
    }
    if (finished) {
        vSemaphoreDelete(finished);
    }
    worker_release(&first);
    worker_release(&second);
    return status;
}
