#ifndef PQR_STDIO_H
#define PQR_STDIO_H

#include <stdio.h>

#include "pqr.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    FILE *file;
    uint64_t position;
} pqr_stdio_state;

pqr_status pqr_stdio_source(pqr_stdio_state *state, FILE *file, pqr_source *source);

#ifdef __cplusplus
}
#endif

#endif
