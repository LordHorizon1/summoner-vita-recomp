/* The drawing of fire, smoke and other see-through things, written directly: they come as hundreds of small
 * polygons a frame, and the game goes through several small routines for each corner of each of them.
 * Same arithmetic as the original on the PC, single precision on the Vita. */
#include <stdlib.h>
#include <string.h>
#include "guest.h"

#if defined(__vita__) || defined(GROUND_SINGLE)
typedef float real;
#else
typedef double real;
#endif

uint32_t guest_call(CPU *c, uint32_t fn, int n, const uint32_t *args);
void gl_fan(uint32_t pos, uint32_t tex, uint32_t col, uint32_t count);          /* gl.c */

#define ARG_(i) rd32(c->r[4] + 4 + 4 * (i))
#define F(p, at) (*(float *)((p) + (at)))

/* 0x50e890: on which sides a corner (seen from the camera) is outside the view */
static uint32_t clip(CPU *c) {
    uint8_t *v = (uint8_t *)HOST(ARG_(0));
    const float x = F(v, 0), y = F(v, 4), z = F(v, 8);
    uint32_t out = 0;
    if (x > z) out |= 4;
    if (y > z) out |= 0x10;
    if (-z > x) out |= 2;
    if (-z > y) out |= 8;
    if (!(z > rdf32(0x57eb84u))) out |= 0x20;
    if (rd8(0x2692e84u) && z > rdf32(0x2692e8cu)) out |= 1;
    v[0x18] = (uint8_t)out;
    return out;
}

/* 0x50ea50: where a corner is on the screen */
static uint32_t project(CPU *c) {
    uint8_t *v = (uint8_t *)HOST(ARG_(0));
    const float z = F(v, 8);
    real w, y;
    float x;
    if (v[0x19] & 3) return v[0x19];
    if (!(z > 0)) return v[0x19] |= 2;
    v[0x19] |= 1;
    w = (real)1 / z;
    F(v, 0x14) = (float)w;
    x = (float)(w * F(v, 0) + 1);
    y = 1 - w * F(v, 4);
    if (!(x > 0)) x = 0; else if (x >= 2) x = 2;
    if (!(y > 0)) y = 0; else if (y >= 2) y = 2;
    F(v, 0xc) = (float)((real)rdf32(0x2692824u) * x + (int32_t)rd32(0x25d8d5cu));
    F(v, 0x10) = (float)((real)rdf32(0x26927e8u) * y + (int32_t)rd32(0x25d8d60u));
    return v[0x19];
}

/* 0x551f90: is a group of points completely behind one of some planes? */
static uint32_t outside(CPU *c) {
    int n = (int)ARG_(0), planes = (int)ARG_(3), i, k;
    const float *at = (const float *)HOST(ARG_(1)), *p = (const float *)HOST(ARG_(2));
    const real radius = rdf32(c->r[4] + 20), eps = rdf32(0x581930u);
    for (k = 0; k < planes; k++, p += 4) {
        const float *q = at;
        for (i = 0; i < n; i++, q += 3) {
            const real d = (real)q[2] * p[2] + (real)q[1] * p[1] + (real)q[0] * p[0] + p[3];
            if (!(d > radius + eps) && !(d >= radius - eps)) break;
        }
        if (i == n) return 0;
    }
    return 1;
}

/* 0x550080: draw one polygon. The arrays go where the original has them, below the stack pointer. */
#define P_COLOR 0x10u
#define P_POS 0x88u
#define P_TEX 0x1f0u
static uint32_t frame_of(const CPU *c) { return c->r[4] - 0x3d0u; }
static void polygon(CPU *c, uint32_t count, uint32_t corners, int show) {
    uint32_t e = frame_of(c), i;
    const uint8_t opaque = rd8(0x5ad859u), white = rd8(0x5ad858u);
    const uint8_t *flat = (const uint8_t *)HOST(0x25d8d84u);
    const float *table = (const float *)HOST(0x25d88d0u);
    const real tu = rdf32(0x5ad85cu), tv = rdf32(0x5ad860u), far = (real)rdf32(0x5a729cu) * rdf32(0x5a72a0u), top = rdf32(0x5a72a4u);
    uint8_t *col = (uint8_t *)HOST(e + P_COLOR);
    float *pos = (float *)HOST(e + P_POS), *tex = (float *)HOST(e + P_TEX);
    for (i = 0; i < count; i++, col += 4, pos += 3, tex += 4) {
        const uint8_t *v = (const uint8_t *)HOST(rd32(corners + 4 * i));
        real depth;
        col[3] = opaque ? 255 : v[0x1a] & 8 ? v[0x2f] : flat[3];
        if (white) col[0] = col[1] = col[2] = 255;
        else if (v[0x1a] & 4) {
            col[0] = (uint8_t)(int)table[v[0x2c]]; col[1] = (uint8_t)(int)table[v[0x2d]]; col[2] = (uint8_t)(int)table[v[0x2e]];
        } else col[0] = flat[0], col[1] = flat[1], col[2] = flat[2];
        if (v[0x1a] & 1) {
            const float q = F(v, 0x14);
            tex[2] = 0; tex[3] = q;
            tex[0] = (float)((real)q * F(v, 0x1c) * tu);
            tex[1] = (float)(tv * F(v, 0x20) * q);
        }
        pos[0] = F(v, 0xc); pos[1] = F(v, 0x10);
        depth = far * (float)((real)1 / F(v, 8));
        pos[2] = (float)(top < depth ? top : depth);
    }
    if (show) gl_fan(e + P_POS, e + P_TEX, e + P_COLOR, count);
}
/* texture and settings of a polygon, the game's own code (it remembers what is set) */
static void settings(CPU *c, uint32_t mode) {
    uint32_t args[3] = {mode, rd32(0x25d8d88u), 0};
    CPU at = *c;
    c->r[4] = frame_of(c);
    guest_call(c, 0x54f350u, 3, args);
    *c = at;
}

/* 0x507a80: a polygon in one or more layers */
static int layers(CPU *c) {
    uint32_t n = ARG_(0), corner = ARG_(1), count = ARG_(2), layer = ARG_(3), list, i, k;
    CPU at = *c;
    if (rd32(0x25d8d3cu) != 0x68 || rd8(0x25d8dc0u) || n == 0 || n > 28) return 0;
    c->r[4] -= 0xa0;
    list = c->r[4] + 0x1c;
    for (i = 0; i < n; i++) wr32(list + 4 * i, rd32(rd32(corner + 4 * i)));
    for (k = 0; (int)k < (int)count; k++, layer += 0x14) {
        const uint8_t *l = (const uint8_t *)HOST(layer);
        uint32_t color[4], uv[2] = {rd32(layer + 4), 0xffffffffu};
        for (i = 0; i < n; i++) {
            uint8_t *v = (uint8_t *)HOST(rd32(list + 4 * i));
            const uint8_t *from = (const uint8_t *)HOST(rd32(corner + 4 * i) + 4 + 12 * k);
            uint8_t has = 0;
            if (l[8]) { memcpy(v + 0x1c, from, 8); has |= 1; }
            if (l[9]) { v[0x2c] = from[8]; v[0x2d] = from[9]; v[0x2e] = from[10]; has |= 4; }
            if (l[10]) { v[0x2f] = from[11]; has |= 8; }
            v[0x1a] = has;
        }
        for (i = 0; i < 3; i++) color[i] = l[9] ? 255 : l[13 + i];
        color[3] = l[10] ? 255 : l[16];
        if ((color[0] | color[1] << 8 | color[2] << 16 | color[3] << 24) != rd32(0x25d8d84u)) guest_call(c, 0x506b90u, 4, color);
        wr32(0x25d8d88u, uv[0]);
        wr32(0x25d8d8cu, uv[1]);
        settings(c, rd32(layer));
        polygon(c, n, list, 1);
    }
    *c = at;
    return 1;
}

/* the sorting by depth in 0x545d70: the same steps, without looking up every depth again */
#define QUEUE 0x2ee5330u
static void sort(uint32_t *item, int n) {
    static float key[1100];
    int gap, i, j;
    for (i = 0; i < n; i++) key[i] = rdf32(item[i] + 4);
    for (gap = n / 2; gap > 0; gap /= 2)
        for (i = gap; i < n; i++) {
            const uint32_t moved = item[i];
            const float depth = key[i];
            for (j = i - gap; j >= 0 && !(key[j] >= depth); j -= gap) item[j + gap] = item[j], key[j + gap] = key[j];
            item[j + gap] = moved;
            key[j + gap] = depth;
        }
}

#ifndef __vita__
/* SUMMONER_FIRE_OLD=1: the original routines; SUMMONER_FIRE_CHECK=1: both, compared */
void f_0050e890(CPU *c); void f_0050ea50(CPU *c); void f_00551f90(CPU *c); void f_00550080(CPU *c);
static int old = -1, check, inner;
static unsigned done[6], wrong[6];
static double worst[6];
static uint32_t ours[1100];
static int original(void) {
    if (old < 0) old = getenv("SUMMONER_FIRE_OLD") != 0, check = getenv("SUMMONER_FIRE_CHECK") != 0;
    return old || inner;
}
static void report(int kind, int differs, const char *what) {
    static unsigned total;
    done[kind]++;
    if (differs && wrong[kind]++ < 5) plat_log("FIRE DIFFERS: %s", what);
    if (++total % 200000 == 0)
        plat_log("fire check: clip %u (%u differ), place %u (%u, by %g), outside %u (%u), polygon %u (%u, by %g), sort %u (%u)", done[0], wrong[0],
                 done[1], wrong[1], worst[1], done[2], wrong[2], done[3], wrong[3], worst[3], done[4], wrong[4]);
}
static int floats(int kind, const float *a, const float *b, int n) {
    int i, bad = 0;
    for (i = 0; i < n; i++) {
        double d = a[i] - (double)b[i], size = b[i] < 0 ? -b[i] : b[i];
        if (d < 0) d = -d;
        if (size > 1) d /= size;
        if (d > worst[kind]) worst[kind] = d;
        if (memcmp(a + i, b + i, 4)) bad = 1;
#ifdef GROUND_SINGLE
        if (d < 1e-3) bad = 0;
#endif
    }
    return bad;
}
#endif

int fire_clip(CPU *c) {
#ifndef __vita__
    if (original()) return 0;
    if (check) {
        uint32_t v = ARG_(0), mine = clip(c);
        inner = 1; f_0050e890(c); inner = 0;
        report(0, rd8(v + 0x18) != mine || (c->r[0] & 0xff) != mine, "clip");
        return 1;
    }
#endif
    c->r[0] = clip(c);
    c->r[4] += 4;
    return 1;
}
int fire_project(CPU *c) {
#ifndef __vita__
    if (original()) return 0;
    if (check) {
        uint32_t v = ARG_(0), mine;
        uint8_t before[0x30], after[0x30];
        memcpy(before, HOST(v), 0x30);
        mine = project(c);
        memcpy(after, HOST(v), 0x30);
        memcpy(HOST(v), before, 0x30);
        inner = 1; f_0050ea50(c); inner = 0;
        report(1, floats(1, (float *)(after + 12), (float *)HOST(v + 12), 3) || after[0x19] != rd8(v + 0x19) || (c->r[0] & 0xff) != mine, "place");
        return 1;
    }
#endif
    c->r[0] = project(c);
    c->r[4] += 4;
    return 1;
}
int fire_outside(CPU *c) {
    if ((int)ARG_(0) <= 0) return 0;
#ifndef __vita__
    if (original()) return 0;
    if (check) {
        uint32_t mine = outside(c);
        inner = 1; f_00551f90(c); inner = 0;
        report(2, c->r[0] != mine, "outside");
        return 1;
    }
#endif
    c->r[0] = outside(c);
    c->r[4] += 4;
    return 1;
}
int fire_polygon(CPU *c) {
    uint32_t n = ARG_(0), mode = ARG_(2);
    if (rd8(0x25d8dc0u) || (int)n <= 0 || n > 30) return 0;             /* recoloured: the original */
#ifndef __vita__
    if (original()) return 0;
    if (check) {
        static uint8_t mine[0x3d0];
        uint32_t e = frame_of(c), corners = ARG_(1), i, bad;
        settings(c, mode);
        polygon(c, n, corners, 0);
        memcpy(mine, HOST(e), sizeof mine);
        inner = 1; f_00550080(c); inner = 0;
        bad = memcmp(mine + P_COLOR, HOST(e + P_COLOR), 4 * n) != 0;
        bad |= floats(3, (float *)(mine + P_POS), (float *)HOST(e + P_POS), 3 * (int)n);
        for (i = 0; i < n; i++)
            if (rd8(rd32(corners + 4 * i) + 0x1a) & 1) bad |= floats(3, (float *)(mine + P_TEX + 16 * i), (float *)HOST(e + P_TEX + 16 * i), 4);
        report(3, bad, "polygon");
        return 1;
    }
#endif
    settings(c, mode);
    polygon(c, n, ARG_(1), 1);
    c->r[4] += 4;
    return 1;
}
int fire_layers(CPU *c) {
#ifndef __vita__
    if (original() || check) return 0;
#endif
    if (!layers(c)) return 0;
    c->r[4] += 4;
    return 1;
}
void fire_sort(CPU *c) {                /* answers in EDX whether it is done */
    int n = (int)rd32(0x2f076e8u);
    c->r[2] = 0;
    if (n < 0 || n > 1090) return;
#ifndef __vita__
    if (original()) return;
    if (check) {
        memcpy(ours, HOST(QUEUE), 4 * n);
        sort(ours, n);
        return;
    }
#endif
    sort((uint32_t *)HOST(QUEUE), n);
    c->r[2] = 1;
}
void fire_sorted(CPU *c) {
    (void)c;
#ifndef __vita__
    if (check && !old) report(4, memcmp(ours, HOST(QUEUE), 4 * rd32(0x2f076e8u)) != 0, "sort");
#endif
}
