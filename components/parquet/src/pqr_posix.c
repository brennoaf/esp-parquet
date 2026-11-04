#include "pqr_posix.h"

#include <errno.h>
#include <unistd.h>

static pqr_status posix_read(void *context, uint64_t offset, uint8_t *data, size_t length)
{
    pqr_posix_state *state = context;
    if (state->position != offset) {
        if (lseek(state->fd, (off_t)offset, SEEK_SET) < 0) {
            state->position = UINT64_MAX;
            return PQR_ERR_IO;
        }
        state->position = offset;
    }
    while (length > 0) {
        ssize_t count = read(state->fd, data, length);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            state->position = UINT64_MAX;
            return PQR_ERR_IO;
        }
        data += count;
        length -= (size_t)count;
        state->position += (uint64_t)count;
    }
    return PQR_OK;
}

pqr_status pqr_posix_source(pqr_posix_state *state, int fd, pqr_source *source)
{
    if (!state || fd < 0 || !source) {
        return PQR_ERR_ARGUMENT;
    }
    off_t size = lseek(fd, 0, SEEK_END);
    if (size < 0) {
        return PQR_ERR_IO;
    }
    state->fd = fd;
    state->position = (uint64_t)size;
    *source = (pqr_source){ .context = state, .read = posix_read, .size = (uint64_t)size };
    return PQR_OK;
}
