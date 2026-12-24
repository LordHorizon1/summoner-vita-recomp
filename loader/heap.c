/* First-fit guest heap with boundary tags. Block: [size|used][prev size][payload]. */
#include "guest.h"

#define HDR 16u
#define USED 1u

static uint32_t rover, used_now, used_peak;

static uint32_t bsize(uint32_t b) { return rd32(b) & ~15u; }
static int bused(uint32_t b) { return rd32(b) & USED; }

static void setblock(uint32_t b, uint32_t size, uint32_t used) {
    wr32(b, size | used);
    if (b + size < G_HEAP_END) wr32(b + size + 4, size);
}

void gheap_init(void) {
    setblock(G_HEAP, G_HEAP_END - G_HEAP, 0);
    wr32(G_HEAP + 4, 0);
    rover = G_HEAP;
}

uint32_t gheap_alloc(uint32_t size, int zero) {
    uint32_t need, b, start;
    int wrapped = 0;
    if (size > G_HEAP_END - G_HEAP - HDR) return 0;
    need = HDR + ((size + 15u) & ~15u);
    if (need == HDR) need += 16;
    b = start = rover;
    for (;;) {
        uint32_t s = bsize(b);
        if (!bused(b) && s >= need) {
            if (s - need >= HDR + 16) {
                setblock(b + need, s - need, 0);
                setblock(b, need, USED);
                rover = b + need;
            } else {
                need = s;
                setblock(b, s, USED);
                rover = G_HEAP;
            }
            used_now += need;
            if (used_now > used_peak) used_peak = used_now;
            if (zero) memset(HOST(b + HDR), 0, need - HDR);
            return b + HDR;
        }
        b += s;
        if (b >= G_HEAP_END) {
            b = G_HEAP;
            wrapped = 1;
        }
        if (wrapped && b >= start) return 0;
    }
}

void gheap_free(uint32_t p) {
    uint32_t b, s, n;
    if (p < G_HEAP + HDR || p >= G_HEAP_END) return;
    b = p - HDR;
    if (!bused(b)) return;
    s = bsize(b);
    used_now -= s;
    n = b + s;
    if (n < G_HEAP_END && !bused(n)) s += bsize(n);
    if (rd32(b + 4)) {
        uint32_t prev = b - rd32(b + 4);
        if (!bused(prev)) {
            s += bsize(prev);
            b = prev;
        }
    }
    setblock(b, s, 0);
    rover = b;
}

uint32_t gheap_size(uint32_t p) { return bsize(p - HDR) - HDR; }

uint32_t gheap_realloc(uint32_t p, uint32_t size, int zero, int in_place_only) {
    uint32_t old = gheap_size(p), q;
    if (size <= old) return p;
    if (in_place_only) return 0;
    q = gheap_alloc(size, zero);
    if (!q) return 0;
    memcpy(HOST(q), HOST(p), old);
    gheap_free(p);
    return q;
}

uint32_t gheap_peak(void) { return used_peak; }
