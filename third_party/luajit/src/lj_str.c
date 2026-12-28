/*
** String handling.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#define lj_str_c
#define LUA_CORE

#include "lj_obj.h"
#include "lj_gc.h"
#include "lj_err.h"
#include "lj_str.h"
#include "lj_char.h"
#include "lj_prng.h"
#include "lj_gmod.h"

/* -- String helpers ------------------------------------------------------ */

/* Ordered compare of strings. Assumes string data is 4-byte aligned. */
int32_t LJ_FASTCALL lj_str_cmp(GCstr *a, GCstr *b)
{
  MSize i, n = a->len > b->len ? b->len : a->len;
  for (i = 0; i < n; i += 4) {
    /* Note: innocuous access up to end of string + 3. */
    uint32_t va = *(const uint32_t *)(strdata(a)+i);
    uint32_t vb = *(const uint32_t *)(strdata(b)+i);
    if (va != vb) {
#if LJ_LE
      va = lj_bswap(va); vb = lj_bswap(vb);
#endif
      i -= n;
      if ((int32_t)i >= -3) {
	va >>= 32+(i<<3); vb >>= 32+(i<<3);
	if (va == vb) break;
      }
      return va < vb ? -1 : 1;
    }
  }
  return (int32_t)(a->len - b->len);
}

/* Find fixed string p inside string s. */
const char *lj_str_find(const char *s, const char *p, MSize slen, MSize plen)
{
  if (plen <= slen) {
    if (plen == 0) {
      return s;
    } else {
      int c = *(const uint8_t *)p++;
      plen--; slen -= plen;
      while (slen) {
	const char *q = (const char *)memchr(s, c, slen);
	if (!q) break;
	if (memcmp(q+1, p, plen) == 0) return q;
	q++; slen -= (MSize)(q-s); s = q;
      }
    }
  }
  return NULL;
}

/* Check whether a string has a pattern matching character. */
int lj_str_haspattern(GCstr *s)
{
  const char *p = strdata(s), *q = p + s->len;
  while (p < q) {
    int c = *(const uint8_t *)p++;
    if (lj_char_ispunct(c) && strchr("^$*+?.([%-", c))
      return 1;  /* Found a pattern matching char. */
  }
  return 0;  /* No pattern matching chars found. */
}

/* -- String hashing ------------------------------------------------------ */

/* Keyed sparse ARX string hash. Constant time. */
static StrHash hash_sparse(uint64_t seed, const char *str, MSize len)
{
  /* Constants taken from lookup3 hash by Bob Jenkins. */
  StrHash a, b, h = len ^ (StrHash)seed;
  if (len >= 4) {  /* Caveat: unaligned access! */
    a = lj_getu32(str);
    h ^= lj_getu32(str+len-4);
    b = lj_getu32(str+(len>>1)-2);
    h ^= b; h -= lj_rol(b, 14);
    b += lj_getu32(str+(len>>2)-1);
  } else {
    a = *(const uint8_t *)str;
    h ^= *(const uint8_t *)(str+len-1);
    b = *(const uint8_t *)(str+(len>>1));
    h ^= b; h -= lj_rol(b, 14);
  }
  a ^= h; a -= lj_rol(h, 11);
  b ^= a; b -= lj_rol(a, 25);
  h ^= b; h -= lj_rol(b, 16);
  return h;
}

#if LUAJIT_SECURITY_STRHASH
/* Keyed dense ARX string hash. Linear time. */
static LJ_NOINLINE StrHash hash_dense(uint64_t seed, StrHash h,
				      const char *str, MSize len)
{
  StrHash b = lj_bswap(lj_rol(h ^ (StrHash)(seed >> 32), 4));
  if (len > 12) {
    StrHash a = (StrHash)seed;
    const char *pe = str+len-12, *p = pe, *q = str;
    do {
      a += lj_getu32(p);
      b += lj_getu32(p+4);
      h += lj_getu32(p+8);
      p = q; q += 12;
      h ^= b; h -= lj_rol(b, 14);
      a ^= h; a -= lj_rol(h, 11);
      b ^= a; b -= lj_rol(a, 25);
    } while (p < pe);
    h ^= b; h -= lj_rol(b, 16);
    a ^= h; a -= lj_rol(h, 4);
    b ^= a; b -= lj_rol(a, 14);
  }
  return b;
}
#endif

/* -- String interning ---------------------------------------------------- */

#define LJ_STR_MAXCOLL		32

#if LUAJIT_GMOD
/* gthruster64: the ID a string with this text has, except after collisions. */
uint32_t gmod_cost_sid(const char *name, size_t len)
{
  return hash_sparse(0, name, (MSize)len);
}
#endif

/* gthruster64: the sparse hash has no seed, as in beta3 (stock lua_shared), since
** it is the string's ID too (lj_gmod.h). The dense hash, which takes over in
** chains that get too long, keeps the random one. */
#if LUAJIT_GMOD
#define STR_SPARSESEED(g)	0
#else
#define STR_SPARSESEED(g)	((g)->str.seed)
#endif

#if LUAJIT_GMOD
/* gthruster64: halving the string table in parts. The collector halves it at the
** end of a sweep, and to rehash every string of a large table at once takes
** over 10 ms. Halving moves chain i and chain i+half to chain i of the new
** table, whatever the strings' hashes are, so it can stop after any chain:
** until it is done, the chains below gmod_strmoved are in the new table and all
** others in the old one (str_chain). Not while there are secondary hashes:
** lj_str_resize decides again which chains need them.
*/
void lj_str_halve_start(lua_State *L)
{
  global_State *g = G(L);
  lj_assertG(!g->gmod_strhalf && !g->str.second, "string table cannot be halved in parts");
  g->gmod_strhalf = lj_mem_newvec(L, (g->str.mask>>1)+1, GCRef);
  g->gmod_strmoved = 0;
}

/* Move up to so many chains. Returns 1 when the new table has taken over. */
int lj_str_halve_part(global_State *g, MSize chains)
{
  GCRef *oldtab = g->str.tab, *newtab = g->gmod_strhalf;
  MSize half = (g->str.mask>>1)+1, i = g->gmod_strmoved;
  MSize end = half - i > chains ? i + chains : half;
  for (; i < end; i++) {
    GCobj *o = gcref(oldtab[i]);
    if (o && gcref(oldtab[i+half])) {
      while (gcnext(o)) o = gcnext(o);
      /* NOBARRIER: The string table is a GC root. */
      setgcrefr(o->gch.nextgc, oldtab[i+half]);
      setgcrefr(newtab[i], oldtab[i]);
    } else {
      setgcrefr(newtab[i], oldtab[o ? i : i+half]);
    }
  }
  g->gmod_strmoved = i;
  if (i < half) return 0;
  lj_str_freetab(g);
  g->str.tab = newtab;
  g->str.mask = half-1;
  g->gmod_strhalf = NULL;
  return 1;
}

void lj_str_halve_finish(global_State *g)
{
  if (g->gmod_strhalf) lj_str_halve_part(g, g->str.mask);
}
#endif

/* The chain for a hash. */
static LJ_AINLINE GCRef *str_chain(global_State *g, StrHash hash)
{
#if LUAJIT_GMOD
  if (LJ_UNLIKELY(g->gmod_strhalf != NULL)) {
    MSize i = hash & (g->str.mask>>1);
    if (i < g->gmod_strmoved) return &g->gmod_strhalf[i];
  }
#endif
  return &g->str.tab[hash & g->str.mask];
}

/* Resize the string interning hash table (grow and shrink). */
void lj_str_resize(lua_State *L, MSize newmask)
{
  global_State *g = G(L);
  GCRef *newtab, *oldtab;
  MSize i;

#if LUAJIT_GMOD
  lj_str_halve_finish(g);
#endif
  oldtab = g->str.tab;

  /* No resizing during GC traversal or if already too big. */
  if (g->gc.state == GCSsweepstring || newmask >= LJ_MAX_STRTAB-1)
    return;

  newtab = lj_mem_newvec(L, newmask+1, GCRef);
  memset(newtab, 0, (newmask+1)*sizeof(GCRef));

#if LUAJIT_SECURITY_STRHASH
  /* Check which chains need secondary hashes. */
  if (g->str.second) {
    int newsecond = 0;
    /* Compute primary chain lengths. */
    for (i = g->str.mask; i != ~(MSize)0; i--) {
      GCobj *o = (GCobj *)(gcrefu(oldtab[i]) & ~(uintptr_t)1);
      while (o) {
	GCstr *s = gco2str(o);
	MSize hash = s->hashalg ? hash_sparse(STR_SPARSESEED(g), strdata(s), s->len) :
				  s->hash;
	hash &= newmask;
	setgcrefp(newtab[hash], gcrefu(newtab[hash]) + 1);
	o = gcnext(o);
      }
    }
    /* Mark secondary chains. */
    for (i = newmask; i != ~(MSize)0; i--) {
      int secondary = gcrefu(newtab[i]) > LJ_STR_MAXCOLL;
      newsecond |= secondary;
      setgcrefp(newtab[i], secondary);
    }
    g->str.second = newsecond;
  }
#endif

  /* Reinsert all strings from the old table into the new table. */
  for (i = g->str.mask; i != ~(MSize)0; i--) {
    GCobj *o = (GCobj *)(gcrefu(oldtab[i]) & ~(uintptr_t)1);
    while (o) {
      GCobj *next = gcnext(o);
      GCstr *s = gco2str(o);
      MSize hash = s->hash;
#if LUAJIT_SECURITY_STRHASH
      uintptr_t u;
      if (LJ_LIKELY(!s->hashalg)) {  /* String hashed with primary hash. */
	hash &= newmask;
	u = gcrefu(newtab[hash]);
	if (LJ_UNLIKELY(u & 1)) {  /* Switch string to secondary hash. */
	  s->hash = hash = hash_dense(g->str.seed, s->hash, strdata(s), s->len);
	  s->hashalg = 1;
	  hash &= newmask;
	  u = gcrefu(newtab[hash]);
	}
      } else {  /* String hashed with secondary hash. */
	MSize shash = hash_sparse(STR_SPARSESEED(g), strdata(s), s->len);
	u = gcrefu(newtab[shash & newmask]);
	if (u & 1) {
	  hash &= newmask;
	  u = gcrefu(newtab[hash]);
	} else {  /* Revert string back to primary hash. */
	  s->hash = shash;
	  s->hashalg = 0;
	  hash = (shash & newmask);
	}
      }
      /* NOBARRIER: The string table is a GC root. */
      setgcrefp(o->gch.nextgc, (u & ~(uintptr_t)1));
      setgcrefp(newtab[hash], ((uintptr_t)o | (u & 1)));
#else
      hash &= newmask;
      /* NOBARRIER: The string table is a GC root. */
      setgcrefr(o->gch.nextgc, newtab[hash]);
      setgcref(newtab[hash], o);
#endif
      o = next;
    }
  }

  /* Free old table and replace with new table. */
  lj_str_freetab(g);
  g->str.tab = newtab;
  g->str.mask = newmask;
}

#if LUAJIT_SECURITY_STRHASH
/* Rehash and rechain all strings in a chain. */
static LJ_NOINLINE GCstr *lj_str_rehash_chain(lua_State *L, StrHash hashc,
					      const char *str, MSize len)
{
  global_State *g = G(L);
  int ow = g->gc.state == GCSsweepstring ? otherwhite(g) : 0;  /* Sweeping? */
  GCRef *strtab;
  MSize strmask;
  GCobj *o;
#if LUAJIT_GMOD
  lj_str_halve_finish(g);
#endif
  strtab = g->str.tab;
  strmask = g->str.mask;
  o = gcref(strtab[hashc & strmask]);
  setgcrefp(strtab[hashc & strmask], (void *)((uintptr_t)1));
  g->str.second = 1;
  while (o) {
    uintptr_t u;
    GCobj *next = gcnext(o);
    GCstr *s = gco2str(o);
    StrHash hash;
    if (ow) {  /* Must sweep while rechaining. */
      if (((o->gch.marked ^ LJ_GC_WHITES) & ow)) {  /* String alive? */
	lj_assertG(!isdead(g, o) || (o->gch.marked & LJ_GC_FIXED),
		   "sweep of undead string");
	makewhite(g, o);
      } else {  /* Free dead string. */
	lj_assertG(isdead(g, o) || ow == LJ_GC_SFIXED,
		   "sweep of unlive string");
	lj_str_free(g, s);
	o = next;
	continue;
      }
    }
    hash = s->hash;
    if (!s->hashalg) {  /* Rehash with secondary hash. */
      hash = hash_dense(g->str.seed, hash, strdata(s), s->len);
      s->hash = hash;
      s->hashalg = 1;
    }
    /* Rechain. */
    hash &= strmask;
    u = gcrefu(strtab[hash]);
    setgcrefp(o->gch.nextgc, (u & ~(uintptr_t)1));
    setgcrefp(strtab[hash], ((uintptr_t)o | (u & 1)));
    o = next;
  }
  /* Try to insert the pending string again. */
  return lj_str_new(L, str, len);
}
#endif

/* Reseed String ID from PRNG after random interval < 2^bits. */
#if LUAJIT_SECURITY_STRID == 1
#define STRID_RESEED_INTERVAL	8
#elif LUAJIT_SECURITY_STRID == 2
#define STRID_RESEED_INTERVAL	4
#elif LUAJIT_SECURITY_STRID >= 3
#define STRID_RESEED_INTERVAL	0
#endif

/* Allocate a new string and add to string interning table. */
static GCstr *lj_str_alloc(lua_State *L, const char *str, MSize len,
			   StrHash hash, int hashalg)
{
  GCstr *s = lj_mem_newt(L, lj_str_size(len), GCstr);
  global_State *g = G(L);
  GCRef *chain;
  uintptr_t u;
  newwhite(g, s);
  s->gct = ~LJ_TSTR;
  s->len = len;
  s->hash = hash;
#ifndef STRID_RESEED_INTERVAL
  s->sid = g->str.id++;
#elif STRID_RESEED_INTERVAL
  if (!g->str.idreseed--) {
    uint64_t r = lj_prng_u64(&g->prng);
    g->str.id = (StrID)r;
    g->str.idreseed = (uint8_t)(r >> (64 - STRID_RESEED_INTERVAL));
  }
  s->sid = g->str.id++;
#else
  s->sid = (StrID)lj_prng_u64(&g->prng);
#endif
  s->reserved = 0;
  s->hashalg = (uint8_t)hashalg;
  /* Clear last 4 bytes of allocated memory. Implies zero-termination, too. */
  *(uint32_t *)(strdatawr(s)+(len & ~(MSize)3)) = 0;
  memcpy(strdatawr(s), str, len);
  /* Add to string hash table. */
  chain = str_chain(g, hash);
  u = gcrefu(*chain);
  setgcrefp(s->nextgc, (u & ~(uintptr_t)1));
  /* NOBARRIER: The string table is a GC root. */
  setgcrefp(*chain, ((uintptr_t)s | (u & 1)));
  if (g->str.num++ > g->str.mask)  /* Allow a 100% load factor. */
#if LUAJIT_GMOD
  {
    GMOD_TSTART(tr);
    lj_str_resize(L, (g->str.mask<<1)+1);  /* Grow string table. */
    GMOD_TLAP(tr, GMOD_GCT_STRRESIZE)
  }
#else
    lj_str_resize(L, (g->str.mask<<1)+1);  /* Grow string table. */
#endif
  return s;  /* Return newly interned string. */
}

/* gthruster64: memcmp(a, b, len) == 0 for the lookup below, 0 < len. Most
** strings are names of up to 16 bytes, and the call costs more than the look. */
static LJ_AINLINE int str_same(const char *a, const char *b, MSize len)
{
  if (len > 16) {
    return memcmp(a, b, len) == 0;
  } else if (len >= 4) {  /* The words from both ends overlap. */
    MSize last = len-4;
    if (((lj_getu32(a) ^ lj_getu32(b)) |
	 (lj_getu32(a+last) ^ lj_getu32(b+last))) != 0)
      return 0;
    return len <= 8 || ((lj_getu32(a+4) ^ lj_getu32(b+4)) |
			(lj_getu32(a+last-4) ^ lj_getu32(b+last-4))) == 0;
  } else {
    return a[0] == b[0] && a[len>>1] == b[len>>1] && a[len-1] == b[len-1];
  }
}

/* Intern a string and return string object. */
GCstr *lj_str_new(lua_State *L, const char *str, size_t lenx)
{
  global_State *g = G(L);
  if (lenx-1 < LJ_MAX_STR-1) {
    MSize len = (MSize)lenx;
    StrHash hash = hash_sparse(STR_SPARSESEED(g), str, len);
#if LUAJIT_GMOD
    StrHash sparse = hash;
    MSize same = 0;
#endif
    MSize coll = 0;
    int hashalg = 0;
    /* Check if the string has already been interned. */
    GCobj *o = gcref(*str_chain(g, hash));
#if LUAJIT_SECURITY_STRHASH
    if (LJ_UNLIKELY((uintptr_t)o & 1)) {  /* Secondary hash for this chain? */
      hashalg = 1;
      hash = hash_dense(g->str.seed, hash, str, len);
      o = (GCobj *)(gcrefu(*str_chain(g, hash)) & ~(uintptr_t)1);
    }
#endif
    while (o != NULL) {
      GCstr *sx = gco2str(o);
      if (sx->hash == hash && sx->len == len) {
	if (str_same(str, strdata(sx), len)) {
	  if (isdead(g, o)) flipwhite(o);  /* Resurrect if dead. */
	  return sx;  /* Return existing string. */
	}
	coll++;
#if LUAJIT_GMOD
	same++;
#endif
      }
      coll++;
      o = gcnext(o);
    }
#if LUAJIT_SECURITY_STRHASH
    /* Rehash chain if there are too many collisions. */
    if (LJ_UNLIKELY(coll > LJ_STR_MAXCOLL) && !hashalg) {
      return lj_str_rehash_chain(L, hash, str, len);
    }
#endif
    /* Otherwise allocate a new string. */
#if LUAJIT_GMOD
    {
      GCstr *s = lj_str_alloc(L, str, len, hash, hashalg);
      if (gmod_pairsorder)  /* See lj_gmod.h. */
	s->sid = (hashalg || same >= GMOD_SID_SAME) ?
		 hash_dense(0, sparse, str, len) : sparse;
      return s;
    }
#else
    return lj_str_alloc(L, str, len, hash, hashalg);
#endif
  } else {
    if (lenx)
      lj_err_msg(L, LJ_ERR_STROV);
    return &g->strempty;
  }
}

void LJ_FASTCALL lj_str_free(global_State *g, GCstr *s)
{
  g->str.num--;
  lj_mem_free(g, s, lj_str_size(s->len));
}

void LJ_FASTCALL lj_str_init(lua_State *L)
{
  global_State *g = G(L);
  g->str.seed = lj_prng_u64(&g->prng);
  lj_str_resize(L, LJ_MIN_STRTAB-1);
}

#if LUAJIT_GMOD && defined(LUA_USE_ASSERT)
/* gthruster64: strings a lookup would not find, or that share their text with
** another one, in the whole table, also while it is being halved. For tests. */
static int str_checkchain(global_State *g, uintptr_t head, StrHash mask,
			  MSize chain, MSize *num)
{
  GCobj *o = (GCobj *)(head & ~(uintptr_t)1), *q;
  int bad = 0;
  for (; o != NULL; o = gcnext(o)) {
    GCstr *s = gco2str(o);
    StrHash sparse = hash_sparse(STR_SPARSESEED(g), strdata(s), s->len);
    int second = (int)(gcrefu(*str_chain(g, sparse)) & 1);
    StrHash want = second ? hash_dense(g->str.seed, sparse, strdata(s), s->len) : sparse;
    (*num)++;
    if (s->hashalg != second || s->hash != want || (want & mask) != chain) bad++;
    for (q = gcnext(o); q != NULL; q = gcnext(q)) {
      GCstr *t = gco2str(q);
      if (t->len == s->len && memcmp(strdata(t), strdata(s), s->len) == 0) bad++;
    }
  }
  return bad;
}

LUA_API int gmod_strcheck(lua_State *L)
{
  global_State *g = G(L);
  MSize i, num = 0, moved = g->gmod_strhalf ? g->gmod_strmoved : 0, half = g->str.mask>>1;
  int bad = 0;
  for (i = 0; i < moved; i++)
    bad += str_checkchain(g, gcrefu(g->gmod_strhalf[i]), half, i, &num);
  for (i = 0; i <= g->str.mask; i++)
    if (!g->gmod_strhalf || (i & half) >= moved)
      bad += str_checkchain(g, gcrefu(g->str.tab[i]), g->str.mask, i, &num);
  return bad + (num != g->str.num);
}
#endif
