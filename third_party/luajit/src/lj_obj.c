/*
** Miscellaneous object handling.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#define lj_obj_c
#define LUA_CORE

#include "lj_obj.h"
#include "lj_gmod.h"

/* Object type names. */
LJ_DATADEF const char *const lj_obj_typename[] = {  /* ORDER LUA_T */
  "no value", "nil", "boolean", "userdata", "number", "string",
  "table", "function", "userdata", "thread", "proto", "cdata"
};

LJ_DATADEF const char *const lj_obj_itypename[] = {  /* ORDER LJ_T */
  "nil", "boolean", "boolean", "userdata", "string", "upval", "thread",
  "proto", "function", "trace", "cdata", "table", "userdata", "number"
};

/* Compare two objects without calling metamethods. */
int LJ_FASTCALL lj_obj_equal(cTValue *o1, cTValue *o2)
{
  if (itype(o1) == itype(o2)) {
    if (tvispri(o1))
      return 1;
    if (!tvisnum(o1))
      return gcrefeq(o1->gcr, o2->gcr);
  } else if (!tvisnumber(o1) || !tvisnumber(o2)) {
    return 0;
  }
  return numberVnum(o1) == numberVnum(o2);
}

/* Return pointer to object or its object data. */
const void * LJ_FASTCALL lj_obj_ptr(global_State *g, cTValue *o)
{
  const void *p;
  UNUSED(g);
  if (tvisudata(o))
    p = uddata(udataV(o));
  else if (tvislightud(o))
    p = lightudV(g, o);
  else if (LJ_HASFFI && tviscdata(o))
    p = cdataptr(cdataV(o));
  else if (tvisgcv(o))
    p = gcV(o);
  else
    p = NULL;
#if LUAJIT_GMOD
  /* gthruster64: stock 29940 masks every result (lj_gmod.h). */
  p = (const void *)((uintptr_t)p | GMOD_PTRMASK);
#endif
  return p;
}

