#include "pqr_stdio.h"

static pqr_status stdio_read(void *context, uint64_t offset, uint8_t *data, size_t length)
{
    pqr_stdio_state *state = context;
    if (state->position != offset) {
        if (fseek(state->file, (long)offset, SEEK_SET) != 0) {
            return PQR_ERR_IO;
        }
        state->position = offset;
    }
    if (fread(data, 1, length, state->file) != length) {
        state->position = UINT64_MAX;
        return PQR_ERR_IO;
    }
    state->position += length;
    return PQR_OK;
}

pqr_status pqr_stdio_source(pqr_stdio_state *state, FILE *file, pqr_source *source)
{
    if (!state || !file || !source || fseek(file, 0, SEEK_END) != 0) {
        return PQR_ERR_ARGUMENT;
    }
    long size = ftell(file);
    if (size < 0) {
        return PQR_ERR_IO;
    }
    state->file = file;
    state->position = (uint64_t)size;
    *source = (pqr_source){ .context = state, .read = stdio_read, .size = (uint64_t)size };
    return PQR_OK;
}
