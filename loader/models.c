/* The heavy loops of the character model drawing (0x50cd00), written directly and shared between cores:
 * moving a mesh's points with the bones, projecting and lighting them (0x50ceb9), and choosing the
 * visible triangles (0x50d4de). Same arithmetic as the original on the PC, single precision on the Vita. */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "guest.h"
#include "jobs.h"

#if defined(__vita__) || defined(GROUND_SINGLE)
typedef float real;
#define ROOT sqrtf
#else
typedef double real;
#define ROOT sqrt
#endif

#define FP(a) ((float *)HOST(a))
#define SCREEN 0x25e74b0u
#define NORMAL 0x2622e48u
#define COLOR 0x2602aa8u
#define UV 0x261b148u
#define PLACE 0x260b748u        /* where the points are in the world */
#define SEEN 0x2674ec8u
#define INDEX 0x26049e8u
#define PART 24

typedef struct {
    int count, moved_light, nlights, guest_light, alpha, tinted;
    const int16_t *same;
    const float *p, *n, *uv;
    const uint8_t *weights, *bones;     /* bones = 0: a model that does not bend */
    const uint8_t *light[128];
    float cx, cy, cz, ambient[3], grade[3], m[9];
    real sx, sy, ox, oy, depth;
    float depth_max;
} Mesh;

static uint8_t to_byte(float v) {
    if (!(v > 0)) v = 0;
    if (!(v < 1)) v = 1;
    return (uint8_t)(int)(v * (real)255);
}

/* 0x51f3b0 with its helper 0x51ec70, lamps that shine all round only */
static void light_point(const Mesh *g, const float *p, const float *n, uint8_t *color) {
    float out[3] = {g->ambient[0], g->ambient[1], g->ambient[2]};
    int i, k;
    for (i = 0; i < g->nlights; i++) {
        const float *f = (const float *)g->light[i], *at = f + (g->moved_light ? 16 : 3);
        float d0 = (float)((real)at[0] - p[0]), d1 = (float)((real)at[1] - p[1]), d2 = (float)((real)at[2] - p[2]), dot, len;
        real v = (real)d2 * n[2] + (real)d1 * n[1] + (real)d0 * n[0], r;
        if (!(v > 0)) continue;
        dot = (float)v;
        r = (real)d0 * d0 + (real)d1 * d1 + (real)d2 * d2;
#ifdef __vita__
        if (r >= f[12] * f[12] && r >= f[11] * f[11]) continue;        /* out of reach: no root needed */
#endif
        r = ROOT(r);
        len = (float)r;
        if (r > 0) dot = (float)((real)dot / len);
        if (len < f[11]) {
            for (k = 0; k < 3; k++) out[k] = (float)((real)dot * f[13 + k] + out[k]);
        } else if (len < f[12]) {
            real a = (1 - ((real)len - f[11]) / ((real)f[12] - f[11])) * dot;
            for (k = 0; k < 3; k++) out[k] = (float)(a * f[13 + k] + out[k]);
        }
    }
    color[0] = to_byte(out[0]); color[1] = to_byte(out[1]); color[2] = to_byte(out[2]);
}

static void tint(const Mesh *g, uint8_t *color) {
    float sum = (float)((color[2] + color[1] + color[0]) * (real)0.75f);
    if (sum > 255) sum = 255;
    color[0] = (uint8_t)(int)((real)g->grade[0] * sum);
    color[1] = (uint8_t)(int)((real)g->grade[1] * sum);
    color[2] = (uint8_t)(int)((real)g->grade[2] * sum);
}

static void put_uv(float *o, const float *uv, float w) {
    o[2] = 0; o[3] = w; o[0] = (float)((real)w * uv[0]); o[1] = (float)((real)w * uv[1]);
}

/* points that are not at the place of an earlier one */
static void own_points(const Mesh *g, int i, int end) {
    const real m0 = g->m[0], m1 = g->m[1], m2 = g->m[2], m3 = g->m[3], m4 = g->m[4], m5 = g->m[5], m6 = g->m[6], m7 = g->m[7], m8 = g->m[8];
    uint8_t *seen = (uint8_t *)HOST(SEEN), *color = (uint8_t *)HOST(COLOR);
    float *screen = FP(SCREEN), *normal = FP(NORMAL), *place = FP(PLACE), *uv = FP(UV);
    int k;
    for (; i < end; i++) {
        const float *p = g->p + 3 * i, *n = g->n + 3 * i;
        float px, py, pz, nx, ny, nz, vx, vy, vz, x, y, z, w;
        real wide;
        if (g->same[i] >= 0) continue;
        if (g->bones) {
            const uint8_t *w8 = g->weights + 8 * i;
            const real a = p[0], b = p[1], c = p[2], d = n[0], e = n[1], f = n[2];
            px = py = pz = nx = ny = nz = 0;
            for (k = 0; k < 4; k++) {
                const float *q;
                real s;
                if (!w8[k]) continue;
                q = (const float *)(g->bones + 48 * w8[4 + k]);
                s = w8[k];
                px = (float)((float)(q[6] * c + q[3] * b + a * q[0] + q[9]) * s + px);
                py = (float)((q[7] * c + q[4] * b + q[1] * a + q[10]) * s + py);
                pz = (float)((float)(q[8] * c + q[5] * b + q[2] * a + q[11]) * s + pz);
                nx = (float)((float)(q[6] * f + q[3] * e + d * q[0] + q[9]) * s + nx);
                ny = (float)((float)(q[1] * d + q[7] * f + q[4] * e + q[10]) * s + ny);
                nz = (float)((float)(q[2] * d + q[8] * f + q[5] * e + q[11]) * s + nz);
            }
            px *= 0.0625f; py *= 0.0625f; pz *= 0.0625f;
            nx *= 0.0625f; ny *= 0.0625f; nz *= 0.0625f;
        } else {
            px = p[0]; py = p[1]; pz = p[2];
            nx = n[0]; ny = n[1]; nz = n[2];
        }
        place[3 * i] = px; place[3 * i + 1] = py; place[3 * i + 2] = pz;
        normal[3 * i] = nx; normal[3 * i + 1] = ny; normal[3 * i + 2] = nz;
        vx = (float)((real)px - g->cx); vy = (float)((real)py - g->cy); vz = (float)((real)pz - g->cz);
        y = (float)(m4 * vy + m5 * vz + m3 * vx);
        z = (float)(m8 * vz + m6 * vx + m7 * vy);
        x = (float)(m1 * vy + m2 * vz + m0 * vx);
        wide = (real)1 / z;
        w = (float)wide;
        screen[3 * i] = (float)((wide * x + 1) * g->sx + g->ox);
        screen[3 * i + 1] = (float)((1 - (real)y * w) * g->sy + g->oy);
        screen[3 * i + 2] = w;
        seen[i] = w >= 0;
        if (!(w >= 0)) continue;
        if (g->bones) {
            real inv = (real)1 / ROOT((real)nx * nx + (real)ny * ny + (real)nz * nz);
            normal[3 * i] = (float)(inv * nx); normal[3 * i + 1] = (float)(inv * ny); normal[3 * i + 2] = (float)(inv * nz);
        }
        color[4 * i + 3] = (uint8_t)g->alpha;
        if (!g->guest_light) {
            light_point(g, place + 3 * i, normal + 3 * i, color + 4 * i);
            if (g->tinted) tint(g, color + 4 * i);
        }
        {
            real depth = g->depth * (float)((real)1 / (float)((real)1 / w));
            screen[3 * i + 2] = !(g->depth_max >= depth) ? g->depth_max : (float)depth;
        }
        put_uv(uv + 4 * i, g->uv + 2 * i, w);
    }
}
static void own_part(const void *ctx, int part) {
    const Mesh *g = (const Mesh *)ctx;
    int a = part * PART, b = a + PART;
    own_points(g, a, b < g->count ? b : g->count);
}

static void mesh_points(CPU *c) {
    static Mesh g;
    uint32_t sp = c->r[4], mesh = c->r[3], skeleton = rd32(0x2682990u), look = rd32(sp + 0xCC), group = rd32(0x2cb45bcu), list;
    uint8_t *seen = (uint8_t *)HOST(SEEN), *color = (uint8_t *)HOST(COLOR);
    float *screen = FP(SCREEN), *place = FP(PLACE), *uv = FP(UV);
    int i, k, n;
    g.count = rd16(mesh + 0x20);
    g.p = FP(c->r[7]); g.n = FP(c->r[5]); g.uv = FP(rd32(mesh + 8));
    g.same = (const int16_t *)HOST(rd32(mesh + 0x10));
    g.weights = (const uint8_t *)HOST(rd32(mesh + 0x14));
    g.bones = skeleton ? (const uint8_t *)HOST(rd32(skeleton + 0x4C)) : 0;
    g.alpha = rd8(look + 8); g.tinted = rd8(0x25d8dc0u) == 1;
    g.cx = rdf32(0x26924a8u); g.cy = rdf32(0x26924acu); g.cz = rdf32(0x26924b0u);
    for (k = 0; k < 9; k++) g.m[k] = rdf32(0x26924d8u + 4 * k);
    for (k = 0; k < 3; k++) { g.grade[k] = rdf32(0x25d8dc4u + 4 * k); g.ambient[k] = rdf32(0x5a8904u + 4 * k); }
    g.sx = rdf32(0x2692824u); g.sy = rdf32(0x26927e8u); g.ox = (int32_t)rd32(0x25d8d5cu); g.oy = (int32_t)rd32(0x25d8d60u);
    g.depth = (real)rdf32(0x5a729cu) * rdf32(0x5a72a0u); g.depth_max = rdf32(0x5a72a4u);
    /* the lamps near this character */
    n = (int)rd32(group * 4 + 0x2c9f99cu);
    list = 0x2c9f9e0u + (group - 1) * 1600;
    g.moved_light = rd32(0x2692e94u) != 0;
    g.nlights = 0;
    g.guest_light = 0;
    for (i = 0; i < n; i++) {
        uint32_t l = rd32(list + 4 * i);
        unsigned kind = rd16(l + 8);
        if (!(kind & 0x4000)) continue;
        kind &= 0x3fff;
        if (kind == 3 || g.nlights == 128) g.guest_light = 1;
        else if (kind == 2) g.light[g.nlights++] = (const uint8_t *)HOST(l);
    }
    if (g.count < 2 * PART) own_points(&g, 0, g.count);
    else jobs_run(own_part, &g, (g.count + PART - 1) / PART);
    for (i = 0; i < g.count; i++) {
        int d = g.same[i];
        if (d < 0) {
            if (!seen[i]) continue;
            if (g.guest_light) {                /* spotlights: the game's own code, on this core */
                uint32_t a = COLOR + 4 * i, arg[8] = {a, a + 1, a + 2, PLACE + 12 * i, NORMAL + 12 * i, 1, 0, 0x437f0000u};
                CPU at = *c;
                extern uint32_t guest_call(CPU *c, uint32_t fn, int n, const uint32_t *args);
                guest_call(c, 0x51F3B0u, 8, arg);
                *c = at;
                if (g.tinted) tint(&g, color + 4 * i);
            } else wr32(0x2cb45c4u, rd32(0x2cb45c4u) + 1), wr32(0x2cb45c8u, rd32(0x2cb45c8u) + n);      /* its counters */
            continue;
        }
        seen[i] = seen[i - d];
        if (!seen[i]) continue;
        memmove(place + 3 * i, place + 3 * (i - d), 12);
        memmove(screen + 3 * i, screen + 3 * (i - d), 12);
        memmove(color + 4 * i, color + 4 * (i - d), 3);
        color[4 * i + 3] = (uint8_t)g.alpha;
        put_uv(uv + 4 * i, g.uv + 2 * i, uv[4 * (i - d) + 3]);
    }
    c->r[6] = rd32(sp + 0xC0);
}

static void mesh_triangles(CPU *c) {
    uint32_t sp = c->r[4], mesh = c->r[3];
    int32_t hidden = (int32_t)rd32(sp + 0x54);
    const uint8_t *tri = (const uint8_t *)HOST(rd32(mesh + 0xC)), *seen = (const uint8_t *)HOST(SEEN);
    const float *place = FP(PLACE);
    uint16_t *out = (uint16_t *)HOST(INDEX), *start = out;
    const float cx = rdf32(0x26924a8u), cy = rdf32(0x26924acu), cz = rdf32(0x26924b0u);
    int i, n = rd16(mesh + 0x22);
    for (i = 0; i < n; i++, tri += 16) {
        const uint32_t *v = (const uint32_t *)tri;
        int flags = *(const int16_t *)(tri + 12);
        if (flags & hidden) continue;
        if (!seen[v[0]] || !seen[v[1]] || !seen[v[2]]) continue;
        if (!(flags & 0x20)) {
            const float *a = place + 3 * v[0], *b = place + 3 * v[1], *d = place + 3 * v[2];
            float e0 = (float)((real)b[0] - a[0]), e1 = (float)((real)b[1] - a[1]), e2 = (float)((real)b[2] - a[2]);
            float f0 = (float)((real)d[0] - b[0]), f1 = (float)((real)d[1] - b[1]), f2 = (float)((real)d[2] - b[2]);
            float nx = (float)((real)e1 * f2 - (real)e2 * f1), ny = (float)((real)e2 * f0 - (real)e0 * f2), nz = (float)((real)e0 * f1 - (real)e1 * f0);
            float x = (float)((real)cx - a[0]), y = (float)((real)cy - a[1]), z = (float)((real)cz - a[2]);
            if (!((real)nz * z + (real)ny * y + (real)nx * x > 0)) continue;
        }
        out[0] = (uint16_t)v[0]; out[1] = (uint16_t)v[1]; out[2] = (uint16_t)v[2];
        out += 3;
    }
    n = (int)(out - start) / 3;
    wr32(sp + 0x20, n);
    c->r[7] = n;
    c->r[6] = rd32(sp + 0xC0);
}

#ifdef __vita__
void model_points(CPU *c) { mesh_points(c); c->r[2] = 1; }
void model_points_done(CPU *c) { (void)c; }
void model_triangles(CPU *c) { mesh_triangles(c); c->r[2] = 1; }
void model_triangles_done(CPU *c) { (void)c; }
#else
static const struct { uint32_t at, size; } arrays[] = {{SCREEN, 12}, {NORMAL, 12}, {COLOR, 4}, {UV, 16}, {PLACE, 12}, {SEEN, 1}, {INDEX, 6}};
static uint8_t *before[7], *ours[7];
static int check = -1, old, open_points, open_tri, n_points, want;
static unsigned total_points, total_tri, wrong, spot, spots, changed_flags;
static double worst[7];
static int checking(void) {
    int k;
    if (check < 0) {
        check = getenv("SUMMONER_GROUND_CHECK") != 0;
        old = getenv("SUMMONER_GROUND_OLD") != 0;
        for (k = 0; k < 7; k++) before[k] = malloc(65536 * 16), ours[k] = malloc(65536 * 16);
    }
    return check;
}
static void compare(int k, int n) {
    const uint8_t *a = ours[k], *b = (const uint8_t *)HOST(arrays[k].at);
    int i, bytes = n * arrays[k].size;
    if (!memcmp(a, b, bytes)) return;
#ifdef GROUND_SINGLE
    for (i = 0; i < (k == 2 || k >= 5 ? bytes : bytes / 4); i++) {
        double d;
        if (k == 2 || k >= 5) { d = abs(a[i] - b[i]); if (d && k >= 5) changed_flags++; }
        else {
            double y = ((const float *)b)[i];
            if (k == 0 && fabs(y) > 2000) continue;
            d = fabs(((const float *)a)[i] - y);
            if (k == 3 && fabs(y) > 1) d /= fabs(y);
        }
        if (d > worst[k]) worst[k] = d;
    }
    return;
#endif
    for (i = 0; a[i] == b[i]; i++) ;
    if (wrong++ < 20) plat_log("MODEL DIFFERS: array %d point %d byte %d of %d: %02x %02x (float %g %g)", k, i / arrays[k].size, i % arrays[k].size, n, a[i], b[i],
                               ((const float *)a)[i / 4], ((const float *)b)[i / 4]);
}
void model_points(CPU *c) {
    CPU at = *c;
    int k;
    uint32_t c4 = rd32(0x2cb45c4u), c8 = rd32(0x2cb45c8u);
    if (!checking()) { if (old) { c->r[2] = 0; return; } mesh_points(c); c->r[2] = 1; return; }
    n_points = rd16(c->r[3] + 0x20);
    for (k = 0; k < 6; k++) memcpy(before[k], HOST(arrays[k].at), n_points * arrays[k].size);
    mesh_points(c);
    if (0) spot++;
    for (k = 0; k < 6; k++) {
        memcpy(ours[k], HOST(arrays[k].at), n_points * arrays[k].size);
        memcpy(HOST(arrays[k].at), before[k], n_points * arrays[k].size);
    }
    {   /* lamps of the kind left to the original */
        uint32_t g = rd32(0x2cb45bcu), i, n = rd32(g * 4 + 0x2c9f99cu);
        for (i = 0; i < n; i++) if ((rd16(rd32(0x2c9f9e0u + (g - 1) * 1600 + 4 * i) + 8) & 0x7fff) == 0x4003) { spots++; break; }
        spot += n;
    }
    wr32(0x2cb45c4u, c4); wr32(0x2cb45c8u, c8);
    *c = at;
    c->r[2] = 0;
    open_points = 1;
}
void model_points_done(CPU *c) {
    int k;
    (void)c;
    if (!open_points) return;
    open_points = 0;
    total_points += n_points;
    for (k = 0; k < 6; k++) compare(k, n_points);
}
void model_triangles(CPU *c) {
    CPU at = *c;
    uint32_t slot = rd32(c->r[4] + 0x20);
    if (!checking()) { if (old) { c->r[2] = 0; return; } mesh_triangles(c); c->r[2] = 1; return; }
    mesh_triangles(c);
    want = (int)c->r[7];
    memcpy(ours[6], HOST(INDEX), want * 6);
    wr32(c->r[4] + 0x20, slot);
    *c = at;
    c->r[2] = 0;
    open_tri = 1;
}
void model_triangles_done(CPU *c) {
    static unsigned meshes;
    if (!open_tri) return;
    open_tri = 0;
    total_tri += want;
    if ((int)c->r[7] != want) { changed_flags++; if (wrong++ < 20) plat_log("MODEL DIFFERS: %d triangles, original %d", want, c->r[7]); }
    else compare(6, want);
    if (++meshes % 5000 == 0)
        plat_log("model check: %u points, %u triangles, %u differences; lamps %u, meshes with spotlights %u; largest: screen %g normal %g colour %g uv %g place %g, other %u",
                 total_points, total_tri, wrong, spot, spots, worst[0], worst[1], worst[2], worst[3], worst[4], changed_flags);
}
#endif
