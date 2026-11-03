#ifndef PQW_STDIO_H
#define PQW_STDIO_H

#include <stdio.h>

#include "pqw.h"

#ifdef __cplusplus
extern "C" {
#endif

pqw_sink pqw_stdio_sink(FILE *file);
pqw_journal pqw_stdio_journal(FILE *file);

#ifdef __cplusplus
}
#endif

#endif
