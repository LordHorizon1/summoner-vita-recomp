/* Does a line hit a triangle? 0x4aea50 with the two routines only it needs here, 0x53ac20 (where the line meets the
 * triangle's plane) and 0x53b6f0 (is that point inside). Asked thousands of times a frame in a fight: every camera
 * and sight line against the world. Same steps and same precision as the original, so the answers are identical. */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "guest.h"

uint32_t guest_call(CPU *c, uint32_t fn, int n, const uint32_t *args);

/* tri: flags at +1, corner numbers at +2, +4, +6, normal at +8. line: start at +0x34, direction and length at +0x40.
 * hit: how many so far, how far along the line the nearest is, where, normal, 0, owner, triangle */
static void triangle(uint32_t tri, uint32_t model, uint32_t owner, uint32_t line, uint32_t hit) {
    static const uint8_t axes[3][2] = {{2, 1}, {0, 2}, {1, 0}};
    const uint8_t *t = (const uint8_t *)HOST(tri);
    const float *n = (const float *)(t + 8), *from = (const float *)HOST(line + 0x34), *way = from + 3, *corner, *a, *b, *d;
    const double dot = (double)n[2] * way[2] + (double)n[1] * way[1] + (double)n[0] * way[0];
    const double third = rdf32(0x581b9cu);
    uint16_t at[3];
    float N[3], g[3], p[3], u0, v0, u1, v1, u2, v2, beta, slope, far;
    double q, alpha;
    int big, i, j;
    if (!(dot > 0)) { N[0] = n[0]; N[1] = n[1]; N[2] = n[2]; slope = (float)-dot; }
    else if (t[1] & 2) { N[0] = -n[0]; N[1] = -n[1]; N[2] = -n[2]; slope = (float)dot; }     /* seen from behind */
    else return;
    if (!(slope < 0 || slope > 0)) return;
    memcpy(at, t + 2, sizeof at);
    corner = (const float *)HOST(rd32(model + 12));
    a = corner + 3 * at[0];
    b = corner + 3 * at[1];
    d = corner + 3 * at[2];
    for (i = 0; i < 3; i++) g[i] = from[i] - (float)(((double)d[i] + b[i] + a[i]) * third);
    far = (float)(((double)g[2] * N[2] + (double)g[1] * N[1] + (double)g[0] * N[0]) / slope);
    if (!(far >= 0) || far > 1) return;
    if (rd32(hit) && !(far < rdf32(hit + 4))) return;
    for (i = 0; i < 3; i++) p[i] = (float)(far * way[i]) + from[i];

    big = fabsf(N[0]) > fabsf(N[1]) ? fabsf(N[0]) > fabsf(N[2]) ? 0 : 2 : fabsf(N[1]) > fabsf(N[2]) ? 1 : 2;
    i = axes[big][N[big] > 0 ? 0 : 1];
    j = axes[big][N[big] > 0 ? 1 : 0];
    u0 = p[i] - a[i]; v0 = p[j] - a[j];
    u1 = b[i] - a[i]; v1 = b[j] - a[j];
    u2 = d[i] - a[i]; v2 = d[j] - a[j];
    if (u1 > rdf32(0x581b74u) && u1 < rdf32(0x581930u)) {
        q = (double)u0 / u2;
        beta = (float)q;
        if (!(q >= 0) || beta > 1) return;
        alpha = (v0 - (double)beta * v2) / v1;
    } else {
        q = ((double)u1 * v0 - (double)v1 * u0) / ((double)v2 * u1 - (double)u2 * v1);
        beta = (float)q;
        if (!(q >= 0) || beta > 1) return;
        alpha = (u0 - (double)beta * u2) / u1;
    }
    if (!(alpha >= 0) || beta + alpha > 1) return;

    wrf32(hit + 4, far);
    memcpy(HOST(hit + 8), p, 12);
    memcpy(HOST(hit + 0x14), N, 12);
    wr32(hit + 0x20, 0);
    wr32(hit + 0x24, owner);
    wr32(hit + 0x28, tri);
    wr32(hit, rd32(hit) + 1);
    wr32(0x247e820u, owner);
    wr32(0x247e81cu, tri);
}

/* 0x4aeef0: which triangles can a line meet? Down the tree of planes that divides the world, nearer side first; where
 * the line crosses a plane, the triangles lying in it are tried and then the other side.
 * a node: packed normal (10 bits each) and two flags for its children, distance, children and triangles */
#define NODES 128
static void walk(CPU *c, const uint32_t *arg) {
    const uint32_t world = arg[0], model = arg[2], owner = arg[3], line = arg[4], out = arg[5], esp = c->r[ESP], local = (esp - 128) & ~15u;
    const uint32_t nodes = rd32(world + 4);
    const double unit = rdf32(0x581ba4u);
    const float *from = (const float *)HOST(line + 0x34), *way = from + 3;
    const double fx = from[0], fy = from[1], fz = from[2], tx = (double)way[0] + from[0], ty = (double)way[1] + from[1], tz = (double)way[2] + from[2];
    const float margin = rdf32(0x5819c0u), below = rdf32(0x581ba0u);
    const int thin = rdf32(line + 0x18) < rdf32(0x581930u);
    uint32_t node = arg[1], later[NODES], crossed[NODES];
    int n = 0;
    memset(HOST(local), 0, 44);
    for (;;) {
        const uint32_t *p = (const uint32_t *)HOST(node);
        const uint32_t w = p[0], kids = p[2] & 0xffff;
        const double nx = (w & 0x3ff) * unit - 1, ny = (w >> 10 & 0x3ff) * unit - 1, nz = (w >> 20 & 0x3ff) * unit - 1;
        float d, s0, s1, lo, hi;
        uint32_t front, back, near_, far_, tris, k, count;
        memcpy(&d, p + 1, 4);
        s0 = (float)(nz * fz + ny * fy + nx * fx + d);
        s1 = (float)(ty * ny + tz * nz + tx * nx + d);
        lo = s0 < s1 ? s0 : s1;
        hi = s0 > s1 ? s0 : s1;
        front = w & 0x80000000u ? kids : 0;
        back = w & 0x40000000u ? kids + (w >> 31) : 0;
        if (s0 >= 0) near_ = front, far_ = back; else near_ = back, far_ = front;
        if (!(lo > margin) && !(hi < below) && n < NODES) {
            later[n] = far_ ? nodes + 12 * far_ : 0;
            crossed[n++] = node;
        }
        if (near_ && !(n == NODES && !(lo > margin) && !(hi < below) && crossed[NODES - 1] != node)) { node = nodes + 12 * near_; continue; }
        do {
            if (!n) return;
            n--;
            tris = rd32(crossed[n] + 8);
            k = tris >> 16 & 0x7fff;
            if (tris & 0x80000000u) { tris = rd32(world) + 2 * k; count = rd16(tris); tris += 2; }
            else { count = 1; tris = 0; }
            for (; count; count--) {
                uint32_t tri = rd32(model + 0x20) + 20 * (tris ? rd16(tris) : k);
                if (tris) tris += 2;
                if (thin) triangle(tri, model, owner, line, local);
                else {
                    uint32_t a[5] = {tri, model, owner, line, local};
                    c->r[ESP] = local - 64;
                    guest_call(c, 0x4aec20u, 5, a);
                    c->r[ESP] = esp;
                }
                if (rd32(local)) {
                    uint32_t so_far = rd32(out);
                    if (so_far && rdf32(out + 4) < rdf32(local + 4)) { wr32(out, so_far + 1); return; }
                    wr32(out, so_far + rd32(local));
                    memcpy(HOST(out + 4), HOST(local + 4), 40);
                    return;
                }
            }
        } while (!later[n]);
        node = later[n];
    }
}

/* SUMMONER_HIT_OLD=1: the original routine; SUMMONER_WALK_CHECK=1: both, compared bit for bit */
int hit_walk(CPU *c) {
    static int old = -1, check, inner;
    uint32_t a[6], i;
    if (old < 0) old = getenv("SUMMONER_HIT_OLD") != 0, check = getenv("SUMMONER_WALK_CHECK") != 0;
    if (old || inner) return 0;
    for (i = 0; i < 6; i++) a[i] = rd32(c->r[ESP] + 4 + 4 * i);
    if (check) {
        static uint32_t done, hits, wrong, thick;
        uint32_t was[13], ours[13];
        memcpy(was, HOST(a[5]), 44); was[11] = rd32(0x247e820u); was[12] = rd32(0x247e81cu);
        walk(c, a);
        memcpy(ours, HOST(a[5]), 44); ours[11] = rd32(0x247e820u); ours[12] = rd32(0x247e81cu);
        memcpy(HOST(a[5]), was, 44); wr32(0x247e820u, was[11]); wr32(0x247e81cu, was[12]);
        inner = 1;
        guest_call(c, 0x4aeef0u, 6, a);
        inner = 0;
        hits += rd32(a[5]) != was[0];
        thick += !(rdf32(a[4] + 0x18) < rdf32(0x581930u));
        if (memcmp(ours, HOST(a[5]), 44) || ours[11] != rd32(0x247e820u) || ours[12] != rd32(0x247e81cu))
            if (wrong++ < 5) plat_log("WALK DIFFERS: count %u/%u, far %08x/%08x", ours[0], rd32(a[5]), ours[1], rd32(a[5] + 4));
        if (++done % 20000 == 0) plat_log("walk check: %u lines (%u thick), %u hits, %u differ", done, thick, hits, wrong);
    } else walk(c, a);
    c->r[ESP] += 4;
    return 1;
}

/* SUMMONER_HIT_OLD=1: the original routine; SUMMONER_HIT_CHECK=1: both, compared bit for bit */
int hit_triangle(CPU *c) {
    static int old = -1, check, inner;
    uint32_t a[5], i;
    if (old < 0) old = getenv("SUMMONER_HIT_OLD") != 0, check = getenv("SUMMONER_HIT_CHECK") != 0;
    if (old || inner) return 0;
    for (i = 0; i < 5; i++) a[i] = rd32(c->r[ESP] + 4 + 4 * i);
    if (check) {
        static uint32_t done, hits, wrong;
        uint32_t was[13], ours[13];
        memcpy(was, HOST(a[4]), 44); was[11] = rd32(0x247e820u); was[12] = rd32(0x247e81cu);
        triangle(a[0], a[1], a[2], a[3], a[4]);
        memcpy(ours, HOST(a[4]), 44); ours[11] = rd32(0x247e820u); ours[12] = rd32(0x247e81cu);
        memcpy(HOST(a[4]), was, 44); wr32(0x247e820u, was[11]); wr32(0x247e81cu, was[12]);
        inner = 1;
        guest_call(c, 0x4aea50u, 5, a);
        inner = 0;
        hits += rd32(a[4]) != was[0];
        if (memcmp(ours, HOST(a[4]), 44) || ours[11] != rd32(0x247e820u) || ours[12] != rd32(0x247e81cu))
            if (wrong++ < 5) plat_log("HIT DIFFERS: count %u/%u, far %08x/%08x, x %08x/%08x", ours[0], rd32(a[4]), ours[1], rd32(a[4] + 4), ours[2], rd32(a[4] + 8));
        if (++done % 500000 == 0) plat_log("hit check: %u triangles, %u hits, %u differ", done, hits, wrong);
    } else triangle(a[0], a[1], a[2], a[3], a[4]);
    c->r[ESP] += 4;
    return 1;
}
