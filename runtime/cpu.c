#include "cpu.h"

uintptr_t g_delta;

double fld80(uint32_t a) {
    uint64_t m = rd64(a);
    uint16_t se = rd16(a + 8);
    int e = se & 0x7fff;
    double v;
    if (e == 0x7fff) v = (m << 1) ? NAN : INFINITY;
    else v = ldexp((double)m, e - 16383 - 63);
    return (se & 0x8000) ? -v : v;
}

void fst80(uint32_t a, double v) {
    uint16_t se = signbit(v) ? 0x8000 : 0;
    uint64_t m = 0;
    int e;
    v = fabs(v);
    if (v != v) { se |= 0x7fff; m = 0xC000000000000000ull; }
    else if (isinf(v)) { se |= 0x7fff; m = 0x8000000000000000ull; }
    else if (v != 0) {
        double f = frexp(v, &e);             /* f in [0.5, 1) */
        m = (uint64_t)ldexp(f, 64);
        se |= (uint16_t)(e + 16382);
    }
    wr64(a, m);
    wr16(a + 8, se);
}

/* A plain FPU+TSC+CMOV part: steers the game away from MMX/SSE paths. */
void x86_cpuid(CPU *c) {
    uint32_t leaf = c->r[EAX];
    c->r[EAX] = c->r[EBX] = c->r[ECX] = c->r[EDX] = 0;
    if (leaf == 0) {
        c->r[EAX] = 1;
        c->r[EBX] = 0x756e6547; c->r[EDX] = 0x49656e69; c->r[ECX] = 0x6c65746e;
    } else if (leaf == 1) {
        c->r[EAX] = 0x00000633;
        c->r[EDX] = (1u << 0) | (1u << 4) | (1u << 15);
    }
}

void x86_rdtsc(CPU *c) {
    static uint64_t t;
    t += 1000;               /* placeholder until the platform timer is wired up */
    c->r[EAX] = (uint32_t)t;
    c->r[EDX] = (uint32_t)(t >> 32);
}

static uint32_t rdn(uint32_t a, int size) {
    return size == 1 ? rd8(a) : size == 2 ? rd16(a) : rd32(a);
}
static void wrn(uint32_t a, int size, uint32_t v) {
    if (size == 1) wr8(a, (uint8_t)v);
    else if (size == 2) wr16(a, (uint16_t)v);
    else wr32(a, v);
}
static uint32_t acc(CPU *c, int size) {
    return size == 4 ? c->r[EAX] : c->r[EAX] & ((1u << (size * 8)) - 1);
}
static void cmpflags(CPU *c, uint32_t a, uint32_t b, int size) {
    int top = size * 8 - 1;
    uint32_t mask = size == 4 ? 0xffffffffu : (1u << (size * 8)) - 1;
    uint32_t r = (a - b) & mask;
    c->cf = a < b;
    c->zf = r == 0;
    c->sf = (uint8_t)((r >> top) & 1);
    c->of = (uint8_t)((((a ^ b) & (a ^ r)) >> top) & 1);
    c->pf = parity(r);
}

/* The rep forms go through the C library where the result is the same: the game
 * measures strings and copies memory with them all the time. */
void x86_movs(CPU *c, int size, int rep) {
    uint32_t n = rep ? c->r[ECX] : 1;
    if (rep && !c->df && n < 0x4000000u) {
        uint32_t bytes = n * (uint32_t)size;
        /* a destination just above the source repeats a pattern: leave that to the loop */
        if (c->r[EDI] - c->r[ESI] >= bytes) {
            memmove(HOST(c->r[EDI]), HOST(c->r[ESI]), bytes);
            c->r[ESI] += bytes;
            c->r[EDI] += bytes;
            c->r[ECX] = 0;
            return;
        }
    }
    uint32_t step = c->df ? (uint32_t)-size : (uint32_t)size;
    while (n--) {
        wrn(c->r[EDI], size, rdn(c->r[ESI], size));
        c->r[ESI] += step;
        c->r[EDI] += step;
    }
    if (rep) c->r[ECX] = 0;
}

void x86_stos(CPU *c, int size, int rep) {
    uint32_t n = rep ? c->r[ECX] : 1;
    uint32_t low = c->r[EAX] & 0xffu;
    if (rep && !c->df && n < 0x4000000u &&
        (size == 1 || (size == 2 && (c->r[EAX] & 0xffffu) == low * 0x101u) || c->r[EAX] == low * 0x1010101u)) {
        memset(HOST(c->r[EDI]), (int)low, n * (uint32_t)size);
        c->r[EDI] += n * (uint32_t)size;
        c->r[ECX] = 0;
        return;
    }
    uint32_t step = c->df ? (uint32_t)-size : (uint32_t)size;
    while (n--) {
        wrn(c->r[EDI], size, c->r[EAX]);
        c->r[EDI] += step;
    }
    if (rep) c->r[ECX] = 0;
}

void x86_lods(CPU *c, int size, int rep) {
    uint32_t n = rep ? c->r[ECX] : 1;
    uint32_t step = c->df ? (uint32_t)-size : (uint32_t)size;
    uint32_t mask = size == 4 ? 0xffffffffu : (1u << (size * 8)) - 1;
    while (n--) {
        c->r[EAX] = (c->r[EAX] & ~mask) | rdn(c->r[ESI], size);
        c->r[ESI] += step;
    }
    if (rep) c->r[ECX] = 0;
}

void x86_scas(CPU *c, int size, int rep) {
    if (size == 1 && rep == 2 && !c->df && c->r[ECX]) {     /* strlen, strchr */
        uint32_t al = c->r[EAX] & 0xffu;
        for (;;) {
            uint32_t n = c->r[ECX] < 4096u ? c->r[ECX] : 4096u;     /* ECX is often "no limit" */
            const uint8_t *from = (const uint8_t *)HOST(c->r[EDI]);
            const uint8_t *hit = (const uint8_t *)memchr(from, (int)al, n);
            if (hit) n = (uint32_t)(hit - from) + 1;
            c->r[EDI] += n;
            c->r[ECX] -= n;
            if (hit || !c->r[ECX]) {
                cmpflags(c, al, from[n - 1], 1);
                return;
            }
        }
    }
    uint32_t step = c->df ? (uint32_t)-size : (uint32_t)size;
    while (!rep || c->r[ECX]) {
        cmpflags(c, acc(c, size), rdn(c->r[EDI], size), size);
        c->r[EDI] += step;
        if (!rep) break;
        c->r[ECX]--;
        if ((rep == 1 && !c->zf) || (rep == 2 && c->zf)) break;
    }
}

void x86_cmps(CPU *c, int size, int rep) {
    uint32_t step = c->df ? (uint32_t)-size : (uint32_t)size;
    while (!rep || c->r[ECX]) {
        cmpflags(c, rdn(c->r[ESI], size), rdn(c->r[EDI], size), size);
        c->r[ESI] += step;
        c->r[EDI] += step;
        if (!rep) break;
        c->r[ECX]--;
        if ((rep == 1 && !c->zf) || (rep == 2 && c->zf)) break;
    }
}
