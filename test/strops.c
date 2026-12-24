/* Random check of the fast rep movs/stos/scas against the plain loops. */
#include "../runtime/cpu.c"
#include <stdio.h>
#include <stdlib.h>
static void ref_movs(CPU *c, int size, int rep) {
    uint32_t n = rep ? c->r[ECX] : 1;
    uint32_t step = c->df ? (uint32_t)-size : (uint32_t)size;
    while (n--) {
        wrn(c->r[EDI], size, rdn(c->r[ESI], size));
        c->r[ESI] += step;
        c->r[EDI] += step;
    }
    if (rep) c->r[ECX] = 0;
}

static void ref_stos(CPU *c, int size, int rep) {
    uint32_t n = rep ? c->r[ECX] : 1;
    uint32_t step = c->df ? (uint32_t)-size : (uint32_t)size;
    while (n--) {
        wrn(c->r[EDI], size, c->r[EAX]);
        c->r[EDI] += step;
    }
    if (rep) c->r[ECX] = 0;
}

static void ref_lods(CPU *c, int size, int rep) {
    uint32_t n = rep ? c->r[ECX] : 1;
    uint32_t step = c->df ? (uint32_t)-size : (uint32_t)size;
    uint32_t mask = size == 4 ? 0xffffffffu : (1u << (size * 8)) - 1;
    while (n--) {
        c->r[EAX] = (c->r[EAX] & ~mask) | rdn(c->r[ESI], size);
        c->r[ESI] += step;
    }
    if (rep) c->r[ECX] = 0;
}

static void ref_scas(CPU *c, int size, int rep) {
    uint32_t step = c->df ? (uint32_t)-size : (uint32_t)size;
    while (!rep || c->r[ECX]) {
        cmpflags(c, acc(c, size), rdn(c->r[EDI], size), size);
        c->r[EDI] += step;
        if (!rep) break;
        c->r[ECX]--;
        if ((rep == 1 && !c->zf) || (rep == 2 && c->zf)) break;
    }
}


#define N 20000u
static uint8_t a[N], b[N], init[N];
static unsigned rnd(unsigned n) { return (((unsigned)rand() << 15) ^ (unsigned)rand()) % n; }
int host_import(CPU *c, uint32_t t) { (void)c; (void)t; return 0; }
int main(void) {
    static void (*fast[3])(CPU *, int, int) = {x86_movs, x86_stos, x86_scas};
    static void (*slow[3])(CPU *, int, int) = {ref_movs, ref_stos, ref_scas};
    static const int sizes[3] = {1, 2, 4};
    unsigned t, i, bad = 0;
    for (t = 0; t < 300000; t++) {
        CPU x, y;
        int op = (int)rnd(3), size = sizes[rnd(3)], rep = (int)rnd(op == 2 ? 3 : 2);
        unsigned len = rnd(8) ? rnd(40) : rnd(1500), spread = 1 + rnd(4);
        memset(&x, 0, sizeof x);
        for (i = 0; i < 8; i++) x.r[i] = rnd(0x7fffffff);
        x.r[ECX] = op == 2 && size == 1 && rep == 2 && rnd(2) ? 0xffffffffu : len;
        x.r[ESI] = 7000 + rnd(200);
        x.r[EDI] = rnd(2) ? x.r[ESI] - 20 + rnd(40) : 13000 + rnd(200);
        if (rnd(3) == 0) x.r[EAX] = rnd(256) * 0x1010101u;
        if (op == 2) x.r[EAX] = (x.r[EAX] & ~0xffu) | rnd(spread);
        x.df = (uint8_t)(rnd(8) == 0 && x.r[ECX] != 0xffffffffu);
        for (i = 0; i < 256; i++) init[rnd(N)] = (uint8_t)rnd(spread);
        if (t % 512 == 0) for (i = 0; i < N; i++) init[i] = (uint8_t)rnd(256);
        for (i = 0; i < 4; i++) init[N - 1 - i] = (uint8_t)x.r[EAX];
        y = x;
        memcpy(a, init, N); memcpy(b, init, N);
        g_delta = (uintptr_t)a; fast[op](&x, size, rep);
        g_delta = (uintptr_t)b; slow[op](&y, size, rep);
        if (memcmp(&x, &y, sizeof x) || memcmp(a, b, N)) {
            if (bad++ < 5) printf("DIFF op %d size %d rep %d df %d\n", op, size, rep, y.df);
        }
    }
    printf("strops: %u cases, %u differences\n", t, bad);
    return bad != 0;
}
