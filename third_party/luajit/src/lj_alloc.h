/*
** Bundled memory allocator.
** Donated to the public domain.
*/

#ifndef _LJ_ALLOC_H
#define _LJ_ALLOC_H

#include "lj_def.h"

#ifndef LUAJIT_USE_SYSMALLOC
LJ_FUNC void *lj_alloc_create(PRNGState *rs);
LJ_FUNC void lj_alloc_setprng(void *msp, PRNGState *rs);
LJ_FUNC void lj_alloc_destroy(void *msp);
#if LUAJIT_GMOD
/* gthruster64: large freed blocks go back to the system in parts, game thread only. */
LJ_FUNC int lj_alloc_return_part(void);
/* Blocks given back at once so far, and the TSC ticks spent on it. */
LJ_FUNC void lj_alloc_sysfree(void *msp, uint64_t *count, uint64_t *ticks);
#endif
LJ_FUNC void *lj_alloc_f(void *msp, void *ptr, size_t osize, size_t nsize);
#endif

#endif
