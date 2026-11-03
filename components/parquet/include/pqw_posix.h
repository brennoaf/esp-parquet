#ifndef PQW_POSIX_H
#define PQW_POSIX_H

#include "pqw.h"

#ifdef __cplusplus
extern "C" {
#endif

pqw_sink pqw_posix_sink(int *fd);
pqw_journal pqw_posix_journal(int *fd);

#ifdef __cplusplus
}
#endif

#endif
