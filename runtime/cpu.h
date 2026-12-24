/* Guest x86 state and helpers shared by all translated code. */
#ifndef CPU_H
#define CPU_H

#include <math.h>
#include <stdint.h>
#include <string.h>

#ifdef _MSC_VER
#define INLINE static __inline
#else
#define INLINE static inline
#endif

enum { EAX, ECX, EDX, EBX, ESP, EBP, ESI, EDI };

typedef struct CPU {
    uint32_t r[8];
    uint8_t cf, zf, sf, of, pf, df;
    uint16_t fsw;       /* condition bits C0..C3 only */
    uint16_t fcw;
    int top;
    double st[8];
    uint32_t fs_base;
} CPU;

typedef void (*GuestFn)(CPU *);

/* host address = g_delta + guest address (wraps on 32-bit hosts) */
extern uintptr_t g_delta;
#define HOST(a) ((void *)(g_delta + (uint32_t)(a)))

/* memcpy keeps unaligned guest accesses legal on ARM */
#define DEF_MEM(N, T) \
    INLINE T rd##N(uint32_t a) { T v; memcpy(&v, HOST(a), sizeof v); return v; } \
    INLINE void wr##N(uint32_t a, T v) { memcpy(HOST(a), &v, sizeof v); }
DEF_MEM(8, uint8_t)
DEF_MEM(16, uint16_t)
DEF_MEM(32, uint32_t)
DEF_MEM(64, uint64_t)
DEF_MEM(f32, float)
DEF_MEM(f64, double)

/* the same with the base in a variable: translated code keeps it in a register (gen.h) */
#define DEF_AT(N, T) \
    INLINE T rda##N(uintptr_t d, uint32_t a) { T v; memcpy(&v, (void *)(d + a), sizeof v); return v; } \
    INLINE void wra##N(uintptr_t d, uint32_t a, T v) { memcpy((void *)(d + a), &v, sizeof v); }
DEF_AT(8, uint8_t)
DEF_AT(16, uint16_t)
DEF_AT(32, uint32_t)
DEF_AT(64, uint64_t)
DEF_AT(f32, float)
DEF_AT(f64, double)

INLINE uint8_t parity(uint32_t v) {
    v &= 0xff;
    v ^= v >> 4;
    return (uint8_t)((0x9669u >> (v & 15)) & 1);
}

INLINE void push32(CPU *c, uint32_t v) { c->r[ESP] -= 4; wr32(c->r[ESP], v); }
INLINE uint32_t pop32(CPU *c) { uint32_t v = rd32(c->r[ESP]); c->r[ESP] += 4; return v; }

/* x87 */
#define ST(i) (c->st[(c->top + (i)) & 7])
INLINE void fpush(CPU *c, double v) { c->top = (c->top - 1) & 7; c->st[c->top] = v; }
INLINE void fpop(CPU *c) { c->top = (c->top + 1) & 7; }
INLINE void fcompare(CPU *c, double a, double b) {
#ifdef __arm__
    /* one comparison; the result bits N Z C V pick the x87 ones */
    static const uint16_t bits[16] = {0, 0x4500, 0, 0x4500, 0x4000, 0, 0x4000, 0x4500, 0x100, 0, 0, 0, 0, 0, 0, 0};
    uint32_t f;
    __asm__("vcmp.f64 %P1, %P2\n\tvmrs %0, fpscr" : "=r"(f) : "w"(a), "w"(b));
    c->fsw = bits[f >> 28];
    return;
#endif
    if (a != a || b != b) c->fsw = 0x4500;
    else if (a < b) c->fsw = 0x0100;
    else if (a == b) c->fsw = 0x4000;
    else c->fsw = 0;
}
INLINE uint16_t fstatus(CPU *c) { return (uint16_t)(c->fsw | ((c->top & 7) << 11)); }
INLINE double fround(CPU *c, double v) {
    switch ((c->fcw >> 10) & 3) {
    case 1: return floor(v);
    case 2: return ceil(v);
    case 3: return trunc(v);
    default: return rint(v);
    }
}
/* out-of-range stores give the x87 "integer indefinite" value */
INLINE uint16_t fist16(CPU *c, double v) {
    v = fround(c, v);
    return (v >= -32768.0 && v <= 32767.0) ? (uint16_t)(int16_t)v : 0x8000u;
}
INLINE uint32_t fist32(CPU *c, double v) {
#ifdef __arm__
    int mode = (c->fcw >> 10) & 3;
    if (v > -2147483648.0 && v < 2147483647.0) {        /* nearly always; no library call */
        if (mode == 3) return (uint32_t)(int32_t)v;
        if (mode == 0) {
            float n;
            __asm__("vcvtr.s32.f64 %0, %P1" : "=t"(n) : "w"(v));    /* rounds to nearest, like the x87 */
            memcpy(&mode, &n, 4);
            return (uint32_t)mode;
        }
    }
#endif
    v = fround(c, v);
    return (v >= -2147483648.0 && v <= 2147483647.0) ? (uint32_t)(int32_t)v : 0x80000000u;
}
INLINE uint64_t fist64(CPU *c, double v) {
#ifdef __arm__
    if (v > -2147483648.0 && v < 2147483647.0) return (uint64_t)(int64_t)(int32_t)fist32(c, v);
#endif
    v = fround(c, v);
    return (v >= -9223372036854775808.0 && v < 9223372036854775808.0)
               ? (uint64_t)(int64_t)v : 0x8000000000000000ull;
}

/* toward zero, whatever the rounding mode (_ftol) */
INLINE uint64_t ftol64(double v) {
    if (v > -2147483648.0 && v < 2147483647.0) return (uint64_t)(int64_t)(int32_t)v;
    return (v >= -9223372036854775808.0 && v < 9223372036854775808.0) ? (uint64_t)(int64_t)v : 0x8000000000000000ull;
}

/* x87 trig leaves |x| >= 2^63 unchanged and raises C2; libm would reduce it */
INLINE int trig_range(CPU *c, double v) {
    if (fabs(v) >= 9223372036854775808.0) { c->fsw |= 0x400; return 0; }
    c->fsw &= ~0x400;
    return 1;
}

double fld80(uint32_t a);
void fst80(uint32_t a, double v);
void x86_cpuid(CPU *c);
void x86_rdtsc(CPU *c);
void x86_trap(CPU *c, uint32_t va, const char *what);
void dispatch(CPU *c, uint32_t target);
int x86_empty_ctor(uint32_t target);
uint32_t stage_clock(void);     /* microseconds, from the platform */
extern volatile uint32_t g_where;       /* the longer function running now, for the sampler */
void x86_movs(CPU *c, int size, int rep);
void x86_stos(CPU *c, int size, int rep);
void x86_lods(CPU *c, int size, int rep);
void x86_scas(CPU *c, int size, int rep);   /* rep: 0 none, 1 repe, 2 repne */
void x86_cmps(CPU *c, int size, int rep);

#endif
