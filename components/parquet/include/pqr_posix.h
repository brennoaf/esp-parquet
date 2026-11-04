#ifndef PQR_POSIX_H
#define PQR_POSIX_H

#include "pqr.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int fd;
    uint64_t position;
} pqr_posix_state;

pqr_status pqr_posix_source(pqr_posix_state *state, int fd, pqr_source *source);

#ifdef __cplusplus
}
#endif

#endif
