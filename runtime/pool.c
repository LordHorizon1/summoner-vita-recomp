/* An index for the game's string pools (stringpool.cpp, 0x544b80..0x544e40).
 *
 * "Find or add" compares a name with every string stored before it, which was
 * most of the processor time spent loading. The pool itself stays exactly as
 * the game lays it out; this only finds the first equal string faster.
 *
 * pool: +0 text, +8 capacity, +12 bytes used, +16 number of strings */
#include <stdlib.h>
#include "cpu.h"

#define STRICMP_LOCALE 0x2fbdc84u       /* 0: only A-Z fold, as here */

typedef struct { uint32_t hash, at; } Slot;             /* at: offset + 1, 0 is empty */
typedef struct { uint32_t pool, text, used, count, slots; Slot *slot; } Index;
#define INDEXES 8
static Index indexes[INDEXES];
static unsigned next_victim;

void f_00544c40(CPU *c);                                /* the game's own "add" */

static uint32_t fold(uint32_t ch) { return ch - 'A' < 26u ? ch + 32 : ch; }

static uint32_t hash_of(const uint8_t *s, uint32_t *len) {
    const uint8_t *p = s;
    uint32_t h = 2166136261u;
    for (; *p; p++) h = (h ^ fold(*p)) * 16777619u;
    *len = (uint32_t)(p - s);
    return h ^ (h >> 15);
}
static int same(const uint8_t *a, const uint8_t *b) {
    for (; fold(*a) == fold(*b); a++, b++)
        if (!*a) return 1;
    return 0;
}

static void drop(Index *x) { free(x->slot); memset(x, 0, sizeof *x); }

/* the game is resetting or re-creating this pool */
void pool_forget(uint32_t pool) {
    int i;
    for (i = 0; i < INDEXES; i++)
        if (indexes[i].pool == pool) drop(&indexes[i]);
}

static Slot *lookup(Index *x, const uint8_t *text, const uint8_t *s, uint32_t hash) {
    uint32_t i = hash & (x->slots - 1);
    for (; x->slot[i].at; i = (i + 1) & (x->slots - 1))
        if (x->slot[i].hash == hash && same(text + x->slot[i].at - 1, s)) break;
    return &x->slot[i];
}

static int grow(Index *x) {
    uint32_t n = x->slots ? x->slots * 2 : 1024, i, j;
    Slot *bigger = (Slot *)calloc(n, sizeof *bigger);
    if (!bigger) return 0;
    for (i = 0; i < x->slots; i++) {
        if (!x->slot[i].at) continue;
        for (j = x->slot[i].hash & (n - 1); bigger[j].at; j = (j + 1) & (n - 1)) {}
        bigger[j] = x->slot[i];
    }
    free(x->slot);
    x->slot = bigger;
    x->slots = n;
    return 1;
}

/* bring the index up to date with strings added since; 0: not a pool we understand */
static int update(Index *x, const uint8_t *text, uint32_t used, uint32_t count) {
    while (x->count < count) {
        uint32_t len, hash;
        Slot *s;
        if (x->used >= used) return 0;
        if (x->count * 2 >= x->slots && !grow(x)) return 0;
        hash = hash_of(text + x->used, &len);
        s = lookup(x, text, text + x->used, hash);
        if (!s->at) { s->hash = hash; s->at = x->used + 1; }        /* the first one wins */
        x->used += len + 1;
        x->count++;
    }
    return x->used == used;
}

/* 0x544cd0, char *__thiscall pool::find_or_add(const char *): returns 1 when done */
int pool_find_or_add(CPU *c) {
    uint32_t pool = c->r[ECX], name = rd32(c->r[ESP] + 4), len, hash;
    uint32_t text = rd32(pool), used = rd32(pool + 12), count = rd32(pool + 16);
    Index *x = 0;
    Slot *s;
    int i;
    if (!name || !text || rd32(STRICMP_LOCALE) || (int32_t)count < 0) return 0;
    for (i = 0; i < INDEXES; i++)
        if (indexes[i].pool == pool) x = &indexes[i];
    if (x && (x->text != text || x->used > used || x->count > count)) drop(x), x = 0;
    if (!x) {
        for (i = 0; i < INDEXES && indexes[i].pool; i++) {}
        x = &indexes[i < INDEXES ? (unsigned)i : next_victim++ % INDEXES];
        drop(x);
        x->pool = pool;
        x->text = text;
    }
    if (!update(x, (const uint8_t *)HOST(text), used, count)) { drop(x); return 0; }
    if (!x->slots && !grow(x)) { drop(x); return 0; }
    hash = hash_of((const uint8_t *)HOST(name), &len);
    s = lookup(x, (const uint8_t *)HOST(text), (const uint8_t *)HOST(name), hash);
#ifdef POOL_CHECK
    {
        extern void pool_check(uint32_t found, uint32_t expected);
        const uint8_t *p = (const uint8_t *)HOST(text), *q = (const uint8_t *)HOST(name);
        uint32_t at = 0, k, found = 0;
        for (k = 0; k < count && !found; k++) {
            if (same(p + at, q)) found = at + 1;
            at += (uint32_t)strlen((const char *)p + at) + 1;
        }
        pool_check(s->at, found);
    }
#endif
    if (!s->at) { f_00544c40(c); return 1; }            /* same arguments, same stack */
    c->r[EAX] = text + s->at - 1;
    c->r[ESP] += 8;                                     /* return address and one argument */
    return 1;
}
