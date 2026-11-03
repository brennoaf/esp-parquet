#include "pqw_posix.h"

#include <errno.h>
#include <unistd.h>

static pqw_status posix_write(void *context, const uint8_t *data, size_t length)
{
    int fd = *(int *)context;
    while (length > 0) {
        ssize_t written = write(fd, data, length);
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written <= 0) {
            return PQW_ERR_IO;
        }
        data += written;
        length -= (size_t)written;
    }
    return PQW_OK;
}

static pqw_status posix_sync(void *context)
{
    return fsync(*(int *)context) == 0 ? PQW_OK : PQW_ERR_IO;
}

static pqw_status posix_rewind(void *context)
{
    return lseek(*(int *)context, 0, SEEK_SET) == 0 ? PQW_OK : PQW_ERR_IO;
}

static pqw_status posix_read(void *context, uint8_t *data, size_t capacity, size_t *length)
{
    int fd = *(int *)context;
    for (;;) {
        ssize_t count = read(fd, data, capacity);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count < 0) {
            return PQW_ERR_IO;
        }
        *length = (size_t)count;
        return PQW_OK;
    }
}

pqw_sink pqw_posix_sink(int *fd)
{
    return (pqw_sink){ .context = fd, .write = posix_write, .sync = posix_sync };
}

pqw_journal pqw_posix_journal(int *fd)
{
    return (pqw_journal){
        .context = fd,
        .write = posix_write,
        .sync = posix_sync,
        .rewind = posix_rewind,
        .read = posix_read,
    };
}
