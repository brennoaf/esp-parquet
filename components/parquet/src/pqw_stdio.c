#include "pqw_stdio.h"

#if defined(_WIN32)
#include <io.h>
#define pqw_fsync(fd) _commit(fd)
#define pqw_fileno(file) _fileno(file)
#else
#include <unistd.h>
#define pqw_fsync(fd) fsync(fd)
#define pqw_fileno(file) fileno(file)
#endif

static pqw_status stdio_write(void *context, const uint8_t *data, size_t length)
{
    return fwrite(data, 1, length, (FILE *)context) == length ? PQW_OK : PQW_ERR_IO;
}

static pqw_status stdio_sync(void *context)
{
    FILE *file = context;
    if (fflush(file) != 0) {
        return PQW_ERR_IO;
    }
    return pqw_fsync(pqw_fileno(file)) == 0 ? PQW_OK : PQW_ERR_IO;
}

static pqw_status stdio_rewind(void *context)
{
    FILE *file = context;
    if (fflush(file) != 0) {
        return PQW_ERR_IO;
    }
    return fseek(file, 0, SEEK_SET) == 0 ? PQW_OK : PQW_ERR_IO;
}

static pqw_status stdio_read(void *context, uint8_t *data, size_t capacity, size_t *length)
{
    FILE *file = context;
    size_t count = fread(data, 1, capacity, file);
    if (count < capacity && ferror(file)) {
        return PQW_ERR_IO;
    }
    *length = count;
    return PQW_OK;
}

pqw_sink pqw_stdio_sink(FILE *file)
{
    return (pqw_sink){ .context = file, .write = stdio_write, .sync = stdio_sync };
}

pqw_journal pqw_stdio_journal(FILE *file)
{
    return (pqw_journal){
        .context = file,
        .write = stdio_write,
        .sync = stdio_sync,
        .rewind = stdio_rewind,
        .read = stdio_read,
    };
}
