/* The heavy loops of the game's ground and scenery drawing (0x491500), written directly instead of
 * instruction by instruction: turning, lighting and projecting the points of a group (0x49175c), and
 * copying its triangles (0x491a7f). The rare cases (cut at the screen edge, another picture, full
 * buffer) stay with the translated code.
 * On the PC everything is calculated in double precision like the original and can be compared with it
 * (SUMMONER_GROUND_CHECK=1); on the Vita single precision, which its processor does several times faster. */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "guest.h"
#include "jobs.h"

#if defined(__vita__) || defined(GROUND_SINGLE)     /* GROUND_SINGLE: test the Vita's arithmetic on the PC */
typedef float real;
#define ROOT sqrtf
#else
typedef double real;
#define ROOT sqrt
#endif

#define FP(a) ((float *)HOST(a))
#define TURNED 0x2400ec8u       /* points as the camera sees them */
#define SCREEN 0x240d9f0u       /* on the screen; third value 1/distance */
#define LIGHT 0x24268f8u
#define OUTSIDE 0x2395cf0u      /* a byte per point: which edges of the view it is outside of */
#define LIT 0x23c5b3cu          /* a byte per point: number of lights reaching it */
#define OUT_POS 0x2419570u
#define OUT_COLOR 0x23fc844u
#define OUT_UV 0x2378770u
#define OUT_UV2 0x2366d70u
#define OUT_MAX 0xfa0

unsigned g_ground_points, g_ground_triangles;       /* since the last look, for tests */

/* 0x48fbb0 */
static uint8_t light(float *out, const float *p, const float *n, int count, uint32_t list) {
    int i, k, reached = 0;
    out[0] = out[1] = out[2] = 0;
    for (i = 0; i < count; i++) {
        const uint8_t *l = HOST(rd32(list + 4 * i));
        const float *f = (const float *)l;
        int fades = l[0x48];
        float dx = f[8] - p[0], dy = f[9] - p[1], dz, dist;
        real z = (real)f[10] - p[2], d2, v;
        dz = (float)z;
        d2 = z * dz + (real)dx * dx + (real)dy * dy;
#ifdef __vita__
        if (fades && d2 > f[20] * f[20]) continue;
#endif
        dist = (float)ROOT(d2);
        if (fades && dist > f[20]) continue;
        if (!(dist >= 1)) v = 1;
        else {
            v = ((real)dz * n[2] + (real)dy * n[1] + (real)dx * n[0]) / dist;
            if (!(v > 0)) continue;
        }
        if (fades && dist > f[19]) v *= ((real)f[20] - dist) / ((real)f[20] - f[19]);
        v = v * f[14] * 0.75f;
        for (k = 0; k < 3; k++) {
            real part = v * f[11 + k];
            if (!(part <= 1)) part = 1;
            out[k] = (float)(part + out[k]);
        }
        reached++;
    }
    for (k = 0; k < 3; k++) if (out[k] >= 1) out[k] = 1;
    return (uint8_t)reached;
}

#define PART 48         /* points in one share of the work */
/* which: 1 = points of their own, 2 = points at the place of an earlier one, 3 = both */
typedef struct { uint32_t sp; int first, count; } PointJob;
static void some_points(uint32_t sp, int from, int to, int which) {
    uint32_t object = rd32(sp + 0x90), model = rd32(object + 4);
    int i = from, end = to;
    int lights = (int)rd32(sp + 0x98), nearer = rd8(sp + 0x11), limited = rd8(0x2692e84u);
    uint32_t list = rd32(sp + 0x9C);
    const int16_t *same = (const int16_t *)HOST(rd32(sp + 0x28)) + (i - (int)rd32(sp + 0x20));
    const float *p = FP(rd32(sp + 0x50) + 12 * i), *normal = FP(rd32(model + 0x10) + 12 * i);
    float *t = FP(TURNED + 12 * i), *s = FP(SCREEN + 12 * i), *l = FP(LIGHT + 12 * i);
    uint8_t *outside = (uint8_t *)HOST(OUTSIDE), *lit = (uint8_t *)HOST(LIT);
    const float cx = rdf32(0x26924a8u), cy = rdf32(0x26924acu), cz = rdf32(0x26924b0u), far_ = rdf32(0x2692e8cu);
    const float *m = FP(0x26924d8u);
    const real m0 = m[0], m1 = m[1], m2 = m[2], m3 = m[3], m4 = m[4], m5 = m[5], m6 = m[6], m7 = m[7], m8 = m[8];
    const real sx = rdf32(0x2692824u), sy = rdf32(0x26927e8u), ox = (int32_t)rd32(0x25d8d5cu), oy = (int32_t)rd32(0x25d8d60u);
    const real shift = (real)rdf32(0x2692e80u) * 0.1f;
    for (; i < end; i++, same++, p += 3, normal += 3, t += 3, s += 3, l += 3) {
        int d = *same;
        if (d >= 0) {               /* same place as an earlier point */
            if (!(which & 2)) continue;
            outside[i] = outside[i - d];
            memmove(t, t - 3 * d, 12);
            if (lights) { memmove(l, l - 3 * d, 12); lit[i] = lit[i - d]; }
            if (!outside[i]) memmove(s, s - 3 * d, 12);
        } else {
            float vx, vy, vz, x, y, z;
            unsigned f = 0;
            if (!(which & 1)) continue;
            if (lights) lit[i] = light(l, p, normal, lights, list);
            vx = p[0] - cx; vy = p[1] - cy; vz = p[2] - cz;
            x = (float)(vz * m2 + vy * m1 + vx * m0);
            y = (float)(vz * m5 + vy * m4 + vx * m3);
            z = (float)(vz * m8 + vy * m7 + vx * m6);
            t[0] = x; t[1] = y; t[2] = z;
            if (x > z) f = 4;
            if (y > z) f |= 0x10;
            if (-z > x) f |= 2;
            if (-z > y) f |= 8;
            if (!(z > 0)) f |= 0x20;
            if (limited && z > far_) f |= 1;
            outside[i] = (uint8_t)f;
            if (!f) {
                real w = (real)1 / z;
                s[0] = (float)((w * x + 1) * sx + ox);
                s[1] = (float)((1 - w * y) * sy + oy);
                s[2] = (float)(nearer ? (real)1 / (z - shift) : w);
            } else {
                s[0] = x; s[1] = y; s[2] = z;
            }
        }
    }
}

static void points_part(const void *ctx, int part) {
    const PointJob *j = (const PointJob *)ctx;
    int a = j->first + part * PART, b = a + PART, end = j->first + j->count;
    some_points(j->sp, a, b < end ? b : end, 1);
}
static void points(uint32_t sp) {
    PointJob j;
    j.sp = sp;
    j.first = (int)rd32(sp + 0x20);
    j.count = (int16_t)rd16(rd32(sp + 0x4C) + 2);
    g_ground_points += j.count > 0 ? j.count : 0;
    if (j.count < 2 * PART) some_points(sp, j.first, j.first + j.count, 3);
    else {
        jobs_run(points_part, &j, (j.count + PART - 1) / PART);
        some_points(sp, j.first, j.first + j.count, 2);
    }
}

/* ---- the second route: one picture per group, points used by index (0x49224f, 0x49279a) ---- */
typedef struct {
    int first, count, lights, nearer, limited, tinted, alpha;
    uint32_t list;
    const int16_t *same;
    const float *p, *normal, *uv;
    const uint8_t *tint;
    float cx, cy, cz, far_, fog, fog_end, fog_scale, da, db, dmax, grade[3], m[9];
    real sx, sy, ox, oy, shift;
} Group;

static int clamp_color(int v) { return v > 255 ? 255 : v; }

/* which: 1 = points of their own, 2 = points at the place of an earlier one, 3 = both */
static void group_points(const Group *g, int i, int end, int which) {
    const int16_t *same = g->same + (i - g->first);
    const float *p = g->p + 3 * i, *normal = g->normal + 3 * i, *uv = g->uv + 2 * i;
    const uint8_t *tint = g->tint + 3 * i;
    float *t = FP(TURNED + 12 * i), *s = FP(OUT_POS + 12 * i), *l = FP(LIGHT + 12 * i), *o = FP(OUT_UV + 16 * i);
    uint8_t *outside = (uint8_t *)HOST(OUTSIDE), *color = (uint8_t *)HOST(OUT_COLOR + 4 * i);
    const real m0 = g->m[0], m1 = g->m[1], m2 = g->m[2], m3 = g->m[3], m4 = g->m[4], m5 = g->m[5], m6 = g->m[6], m7 = g->m[7],
        m8 = g->m[8], sx = g->sx, sy = g->sy, ox = g->ox, oy = g->oy;
    const float cx = g->cx, cy = g->cy, cz = g->cz;
    for (; i < end; i++, same++, p += 3, normal += 3, uv += 2, tint += 3, t += 3, s += 3, l += 3, o += 4, color += 4) {
        int d = *same;
        real w;
        float z;
        if (d >= 0) {
            if (!(which & 2)) continue;
            memmove(t, t - 3 * d, 12);
            outside[i] = outside[i - d];
            if (g->lights) memmove(l, l - 3 * d, 12);
            if (outside[i]) continue;
            memmove(s, s - 3 * d, 12);
            z = t[2];
            w = (real)1 / z;
        } else {
            float vx, vy, vz, x, y;
            unsigned f = 0;
            if (!(which & 1)) continue;
            if (g->lights) light(l, p, normal, g->lights, g->list);
            vx = p[0] - cx; vy = p[1] - cy; vz = p[2] - cz;
            x = (float)(vz * m2 + vy * m1 + vx * m0);
            y = (float)(vz * m5 + vy * m4 + vx * m3);
            z = (float)(vz * m8 + vy * m7 + vx * m6);
            t[0] = x; t[1] = y; t[2] = z;
            if (x > z) f = 4;
            if (y > z) f |= 0x10;
            if (-z > x) f |= 2;
            if (-z > y) f |= 8;
            if (!(z > 0)) f |= 0x20;
            if (g->limited && z > g->far_) f |= 1;
            outside[i] = (uint8_t)f;
            if (f) { s[0] = x; s[1] = y; s[2] = z; continue; }
            w = (real)1 / z;
            {
                const float wf = (float)w;
                real depth = g->nearer ? (real)1 / (float)(z - g->shift) : w;
                depth = depth * g->da * g->db;
                s[0] = (float)(((real)wf * x + 1) * sx + ox);
                s[1] = (float)((1 - (real)wf * y) * sy + oy);
                s[2] = !(g->dmax >= depth) ? g->dmax : (float)depth;
            }
        }
        o[0] = (float)(w * uv[0]); o[1] = (float)(w * uv[1]); o[2] = 0; o[3] = (float)w;
        if (z > g->fog) {
            real q = ((real)g->fog_end - z) * g->fog_scale;
            if (0 > q) q = 0;
            color[3] = (uint8_t)(int)(g->alpha * q);
        } else color[3] = (uint8_t)g->alpha;
        if (g->tinted) {
            real sum = tint[0] + tint[1] + tint[2];
            if (sum > 255) sum = 255;
            color[0] = (uint8_t)(int)(sum * g->grade[0]);
            color[1] = (uint8_t)(int)(sum * g->grade[1]);
            color[2] = (uint8_t)(int)(sum * g->grade[2]);
        } else if (g->lights) {
            color[0] = (uint8_t)clamp_color(tint[0] - (int)(l[0] * (real)-255));
            color[1] = (uint8_t)clamp_color(tint[1] - (int)(l[1] * (real)-255));
            color[2] = (uint8_t)clamp_color(tint[2] - (int)(l[2] * (real)-255));
        } else { color[0] = tint[0]; color[1] = tint[1]; color[2] = tint[2]; }
    }
}
static void group_part(const void *ctx, int part) {
    const Group *g = (const Group *)ctx;
    int a = part * PART, b = a + PART;
    if (b > g->count) b = g->count;
    group_points(g, g->first + a, g->first + b, 1);
}

static void points_b(CPU *c) {
    uint32_t sp = c->r[4], object = rd32(sp + 0x90), model = rd32(object + 4), group = rd32(sp + 0x40);
    static Group g;
    int k;
    g.first = (int)rd32(sp + 0x20);
    g.count = (int16_t)rd16(group + 2);
    g.lights = (int)rd32(sp + 0x98); g.list = rd32(sp + 0x9C);
    g.nearer = rd8(sp + 0x11); g.limited = rd8(0x2692e84u); g.tinted = rd8(0x25d8dc0u);
    g.alpha = (int)rd32(sp + 0x94);
    g.same = (const int16_t *)HOST(rd32(sp + 0x48));
    g.p = FP(rd32(sp + 0x50)); g.normal = FP(rd32(model + 0x10)); g.uv = FP(rd32(model + 0x14));
    g.tint = (const uint8_t *)HOST(rd32(object + 0x68));
    g.cx = rdf32(0x26924a8u); g.cy = rdf32(0x26924acu); g.cz = rdf32(0x26924b0u); g.far_ = rdf32(0x2692e8cu);
    g.fog = rdf32(sp + 0x54); g.fog_end = rdf32(sp + 0x58); g.fog_scale = rdf32(sp + 0x60);
    g.da = rdf32(0x5a729cu); g.db = rdf32(0x5a72a0u); g.dmax = rdf32(0x5a72a4u);
    for (k = 0; k < 3; k++) g.grade[k] = rdf32(0x25d8dc4u + 4 * k);
    for (k = 0; k < 9; k++) g.m[k] = rdf32(0x26924d8u + 4 * k);
    g.sx = rdf32(0x2692824u); g.sy = rdf32(0x26927e8u); g.ox = (int32_t)rd32(0x25d8d5cu); g.oy = (int32_t)rd32(0x25d8d60u);
    g.shift = (real)rdf32(0x2692e80u) * 0.1f;
    if (g.count < 2 * PART) group_points(&g, g.first, g.first + g.count, 3);
    else {
        jobs_run(group_part, &g, (g.count + PART - 1) / PART);
        group_points(&g, g.first, g.first + g.count, 2);
    }
    c->r[6] = rd32(sp + 0x18);
}

/* returns 1 when the group is done, 0 at a triangle that has to be cut */
static int triangles_b(CPU *c) {
    uint32_t sp = c->r[4], object = rd32(sp + 0x90), model = rd32(object + 4);
    int at = (int)rd32(sp + 0x28), end = (int)rd32(sp + 0x18) + (int16_t)rd16(rd32(sp + 0x40));
    uint32_t to = rd32(sp + 0x48), from = to;
    uint16_t *out = (uint16_t *)HOST(to), *start = out;
    const uint8_t *tri = (const uint8_t *)HOST(rd32(model + 0x20) + 20 * at), *outside = (const uint8_t *)HOST(OUTSIDE);
    const float *place = FP(rd32(sp + 0x50));
    const float cx = rdf32(0x26924a8u), cy = rdf32(0x26924acu), cz = rdf32(0x26924b0u);
    for (; at < end; at++, tri += 20) {
        const uint16_t *corner = (const uint16_t *)(tri + 2);
        unsigned fa = outside[corner[0]], fb = outside[corner[1]], fc = outside[corner[2]];
        if (fa & fb & fc) continue;
        if (!(tri[1] & 2)) {
            const float *q = place + 3 * corner[0], *n = (const float *)(tri + 8);
            float x = cx - q[0], y = cy - q[1], z = cz - q[2];
            if (!((real)z * n[2] + (real)y * n[1] + (real)x * n[0] > 0)) continue;
        }
        if (fa | fb | fc) break;
        out[0] = corner[0]; out[1] = corner[1]; out[2] = corner[2];
        out += 3;
    }
    wr32(sp + 0x28, at); wr32(sp + 0x64, 20 * at);
    wr32(sp + 0x48, from + 2 * (uint32_t)(out - start));
    wr32(sp + 0x44, rd32(sp + 0x44) + (uint32_t)(out - start));
    c->r[1] = 20 * at;
    return at >= end;
}

/* The corners of chosen triangles, written where they belong: any core can do any stretch. */
#define TRI_PART 24     /* triangles in one share of the work */
typedef struct {
    int count, lights, nearer, alpha;
    uint32_t tris, uv2s, uv;
    float fog, fog_end, fog_scale, da, db, dmax;
    real shift;
    uint16_t chosen[OUT_MAX / 3 + 2];
} Corners;
static void corners(const Corners *g, int from, int to) {
    const float *uv = FP(g->uv), *turned = FP(TURNED), *screen = FP(SCREEN), *shade = FP(LIGHT);
    int out = g->count + 3 * from, k;
    float *pos = FP(OUT_POS + 12 * out), *o1 = FP(OUT_UV + 16 * out), *o2 = FP(OUT_UV2 + 16 * out);
    uint8_t *color = (uint8_t *)HOST(OUT_COLOR + 4 * out);
    const real shift = g->shift;
    const float fog = g->fog, fog_end = g->fog_end, fog_scale = g->fog_scale, da = g->da, db = g->db, dmax = g->dmax;
    const int lights = g->lights, nearer = g->nearer, alpha = g->alpha;
    for (; from < to; from++) {
        const uint32_t at = g->chosen[from];
        const uint16_t *corner = (const uint16_t *)HOST(g->tris + 20 * at + 2);
        const float *uv2 = FP(g->uv2s + 24 * at);
        for (k = 0; k < 3; k++, pos += 3, o1 += 4, o2 += 4, color += 4) {
            unsigned v = corner[k];
            const float *s = screen + 3 * v;
            const float w = s[2], z = turned[3 * v + 2];
            real depth = nearer ? (real)1 / (z - shift) * da * db : (real)da * w * db;
            pos[0] = s[0]; pos[1] = s[1];
            pos[2] = !(dmax >= depth) ? dmax : (float)depth;
            if (z > fog) {
                real q = ((real)fog_end - z) * fog_scale;
                if (0 > q) q = 0;
                color[3] = (uint8_t)(int)(alpha * q);
            } else color[3] = (uint8_t)alpha;
            if (lights) color[0] = color[1] = color[2] = (uint8_t)(int)(shade[3 * v] * (real)255);
            o1[0] = w * uv[2 * v]; o1[1] = w * uv[2 * v + 1]; o1[2] = 0; o1[3] = w;
            o2[0] = w * uv2[k]; o2[1] = w * uv2[k + 3]; o2[2] = 0; o2[3] = w;
        }
    }
}
static int chosen_count;
static void corners_part(const void *ctx, int part) {
    int a = part * TRI_PART, b = a + TRI_PART;
    corners((const Corners *)ctx, a, b < chosen_count ? b : chosen_count);
}

/* Triangles from the current one on, as long as they are simple. Leaves the state as the original
 * does; returns 1 when the last one of the group is done. */
static int triangles(CPU *c) {
    static Corners g;
    uint32_t sp = c->r[4], object = rd32(sp + 0x90), model = rd32(object + 4);
    int first = (int)rd32(sp + 0x28), end = (int)rd32(sp + 0x18) + (int16_t)rd16(rd32(sp + 0x4C)), at = first;
    int count = (int)c->r[3], start = count, lights = (int)rd32(sp + 0x98), k, n = 0;
    uint32_t picture = rd32(sp + 0x48), pictures = rd32(0xa5a31cu), lit_sum = rd32(sp + 0x44);
    const uint8_t *tri = (const uint8_t *)HOST(rd32(model + 0x20) + 20 * at);
    const uint8_t *kind = (const uint8_t *)HOST(rd32(object + 0xC) + 8 * at);
    const float *place = FP(rd32(sp + 0x50));
    const uint8_t *outside = (const uint8_t *)HOST(OUTSIDE), *lit = (const uint8_t *)HOST(LIT);
    const float cx = rdf32(0x26924a8u), cy = rdf32(0x26924acu), cz = rdf32(0x26924b0u);
    for (; at < end; at++, tri += 20, kind += 8) {
        const uint16_t *corner = (const uint16_t *)(tri + 2);
        unsigned fa = outside[corner[0]], fb = outside[corner[1]], fc = outside[corner[2]];
        int32_t which;
        if (fa & fb & fc) continue;
        if (!(tri[1] & 2)) {                        /* seen from behind? */
            const float *q = place + 3 * corner[0], *n = (const float *)(tri + 8);
            float x = cx - q[0], y = cy - q[1], z = cz - q[2];
            if (!((real)z * n[2] + (real)y * n[1] + (real)x * n[0] > 0)) continue;
        }
        if (fa | fb | fc) break;
        memcpy(&which, kind + 4, 4);
        which = (int32_t)((uint32_t)which << 8) >> 8;
        if (rd32(pictures + 4 * (uint32_t)which) != picture || count + 3 > OUT_MAX) break;
        if (lights) lit_sum += lit[corner[0]] + lit[corner[1]] + lit[corner[2]];
        g.chosen[n++] = (uint16_t)(at - first);
        count += 3;
    }
    if (n) {
        g.count = start; g.lights = lights; g.nearer = rd8(sp + 0x11); g.alpha = (int)rd32(sp + 0x94);
        g.tris = rd32(model + 0x20) + 20 * (uint32_t)first; g.uv2s = rd32(object + 0x10) + 24 * (uint32_t)first; g.uv = rd32(model + 0x14);
        g.fog = rdf32(sp + 0x54); g.fog_end = rdf32(sp + 0x58); g.fog_scale = rdf32(sp + 0x60);
        g.da = rdf32(0x5a729cu); g.db = rdf32(0x5a72a0u); g.dmax = rdf32(0x5a72a4u);
        g.shift = (real)rdf32(0x2692e80u) * 0.1f;
        chosen_count = n;
        if (n < 2 * TRI_PART) corners(&g, 0, n);
        else jobs_run(corners_part, &g, (n + TRI_PART - 1) / TRI_PART);
    }
    g_ground_triangles += n;
    k = at == end;
    if (k) at--;
    wr32(sp + 0x28, at); wr32(sp + 0x6C, 20 * at); wr32(sp + 0x68, 24 * at);
    wr32(sp + 0x40, count);
    wr32(sp + 0x44, lit_sum);
    wr32(sp + 0x24, OUT_POS + 12 * count);
    wr32(sp + 0x14, OUT_COLOR + 4 * count);
    c->r[0] = 24 * at; c->r[1] = object; c->r[3] = count;
    c->r[6] = OUT_UV + 16 * count; c->r[7] = OUT_UV2 + 16 * count;
    return k;
}

#ifdef __vita__
void ground_points(CPU *c) { points(c->r[4]); c->r[2] = 1; }
void ground_triangles(CPU *c) { c->r[2] = triangles(c); }
void ground_points_done(CPU *c) { (void)c; }
void ground_triangles_done(CPU *c) { (void)c; }
void ground_points_b(CPU *c) { points_b(c); c->r[2] = 1; }
void ground_points_b_done(CPU *c) { (void)c; }
void ground_triangles_b(CPU *c) { c->r[2] = triangles_b(c); }
void ground_triangles_b_done(CPU *c) { (void)c; }
#else
/* Check: run ours, keep what it made, put everything back, let the original run, compare. */
#define AREA 0x2366d70u
#define AREA_SIZE (0x2432000u - AREA)
static uint8_t *before, *ours;
static int check = -1, open_points, open_tri, until, ended;
static uint32_t state[12], frame_[0x24];
static unsigned checked_points, checked_tri, wrong;
static double worst[9];
static unsigned lit_points, flags_off;
static int checking(void) {
    if (check < 0) {
        check = getenv("SUMMONER_GROUND_CHECK") != 0;
        if (check) before = malloc(AREA_SIZE), ours = malloc(AREA_SIZE);
    }
    return check;
}
static void keep(uint32_t from, uint32_t size) { memcpy(before + (from - AREA), HOST(from), size); }
static void swap(uint32_t from, uint32_t size) {
    memcpy(ours + (from - AREA), HOST(from), size);
    memcpy(HOST(from), before + (from - AREA), size);
}
static int alike(int kind, uint32_t from, uint32_t size) {
    const uint32_t *a = (const uint32_t *)(ours + (from - AREA)), *b = (const uint32_t *)HOST(from);
    uint32_t i;
#ifdef GROUND_SINGLE
    if (kind == 3 || kind == 4 || kind == 6) {
        for (i = 0; i < size; i++) {
            int d = abs(((const uint8_t *)a)[i] - ((const uint8_t *)b)[i]);
            if (d && kind != 6) flags_off++;
            if (d > worst[kind]) worst[kind] = d;
        }
    } else for (i = 0; i < size / 4; i++) {
        double x = ((const float *)a)[i], y = ((const float *)b)[i], d = fabs(x - y);
        if (kind != 1 && kind != 5) d /= fabs(y) > 1 ? fabs(y) : 1;
        else if (fabs(y) > 2000) continue;
        if (d > worst[kind]) worst[kind] = d;
    }
    return 1;
#endif
    (void)kind;
    if (!memcmp(a, b, size)) return 1;
    for (i = 0; i < size / 4 && a[i] == b[i]; i++) ;
    if (wrong++ < 20) plat_log("GROUND DIFFERS at %x: ours %08x original %08x (%g %g)", from + 4 * i, a[i], b[i],
                               ((const float *)a)[i], ((const float *)b)[i]);
    return 0;
}
static const struct { uint32_t at, size; } arrays[] = {{TURNED, 12}, {SCREEN, 12}, {LIGHT, 12}, {OUTSIDE, 1}, {LIT, 1},
                                                       {OUT_POS, 12}, {OUT_COLOR, 4}, {OUT_UV, 16}, {OUT_UV2, 16}};
static int from_, n_;
static void test_lights(CPU *c) {
    int k;
    if (getenv("SUMMONER_GROUND_LIGHT")) {      /* test lights by some of the points, unused stack holds them */
        static unsigned r = 1;
        uint32_t at = c->r[4] - 0x8000, q = rd32(c->r[4] + 0x50) + 12 * rd32(c->r[4] + 0x20);
        for (k = 0; k < 3; k++) {
            uint32_t l = at + 0x100 * (k + 1), v = q + 12 * ((r = r * 1103515245 + 12345) >> 16) % 24 / 12 * 12;
            int j;
            wr32(at + 4 * k, l);
            for (j = 0; j < 0x60; j += 4) wr32(l + j, 0);
            for (j = 0; j < 3; j++) {
                wrf32(l + 0x20 + 4 * j, rdf32(v + 4 * j) + (float)((int)((r = r * 1103515245 + 12345) >> 16 & 63) - 32) * 0.1f);
                wrf32(l + 0x2C + 4 * j, ((r = r * 1103515245 + 12345) >> 16 & 255) / 255.0f);
            }
            wrf32(l + 0x38, 0.3f + 0.7f * k);
            wr8(l + 0x48, k != 2);
            wrf32(l + 0x4C, 3); wrf32(l + 0x50, 12.0f + 40 * k);
        }
        wr32(c->r[4] + 0x98, 3); wr32(c->r[4] + 0x9C, at);
    }
}
static int original(void) {        /* for timing: leave it all to the original code */
    static int old = -1;
    if (old < 0) old = getenv("SUMMONER_GROUND_OLD") != 0;
    return old;
}
void ground_points(CPU *c) {
    int k;
    if (original()) { c->r[2] = 0; return; }
    if (!checking()) { points(c->r[4]); c->r[2] = 1; return; }
    test_lights(c);
    from_ = (int)rd32(c->r[4] + 0x20);
    n_ = (int16_t)rd16(rd32(c->r[4] + 0x4C) + 2);
    for (k = 0; k < 5; k++) keep(arrays[k].at + from_ * arrays[k].size, n_ * arrays[k].size);
    points(c->r[4]);
    for (k = 0; k < 5; k++) swap(arrays[k].at + from_ * arrays[k].size, n_ * arrays[k].size);
    open_points = 1;
    c->r[2] = 0;
}
void ground_points_done(CPU *c) {
    int k;
    (void)c;
    if (!open_points) return;
    open_points = 0;
    checked_points += n_;
    if (rd32(c->r[4] + 0x98)) lit_points += n_;
    for (k = 0; k < 5; k++) alike(k, arrays[k].at + from_ * arrays[k].size, n_ * arrays[k].size);
}
static const uint8_t slots[] = {0x14, 0x24, 0x28, 0x40, 0x44, 0x68, 0x6C};
static void compare_triangles(CPU *c, int at_end) {
    int k, n = (int)state[1] - from_;
    if (!at_end && until != (int)rd32(c->r[4] + 0x28)) return;
    open_tri = 0;
    if (at_end != ended || c->r[3] != state[1]) { if (wrong++ < 20) plat_log("GROUND DIFFERS: count %d original %d", state[1], c->r[3]); return; }
    checked_tri += n / 3;
    if (n > 0) for (k = 5; k < 9; k++) alike(k, arrays[k].at + from_ * arrays[k].size, n * arrays[k].size);
    if (c->r[6] != state[2] || c->r[7] != state[3]) if (n > 0 && wrong++ < 20) plat_log("GROUND DIFFERS: registers");
    if (!at_end) for (k = 0; k < 7; k++)
        if (rd32(c->r[4] + slots[k]) != frame_[slots[k] / 4 - 5] && wrong++ < 20)
            plat_log("GROUND DIFFERS: slot %x ours %x original %x", slots[k], frame_[slots[k] / 4 - 5], rd32(c->r[4] + slots[k]));
    if (at_end && rd32(c->r[4] + 0x44) != frame_[0x44 / 4 - 5] && wrong++ < 20) plat_log("GROUND DIFFERS: light sum");
}
void ground_triangles(CPU *c) {
    uint32_t saved[7];
    CPU at;
    int k;
        if (original()) { c->r[2] = 0; return; }
    if (!checking()) { c->r[2] = triangles(c); return; }
    if (open_tri) {
        compare_triangles(c, 0);
        c->r[2] = 0;
        return;                 /* the original does the odd one after a comparison itself */
    }
    at = *c;
    from_ = (int)c->r[3];
    for (k = 5; k < 9; k++) keep(arrays[k].at + from_ * arrays[k].size, (OUT_MAX - from_) * arrays[k].size);
    for (k = 0; k < 7; k++) saved[k] = rd32(c->r[4] + slots[k]);
    ended = triangles(c);
    until = (int)rd32(c->r[4] + 0x28);
    state[1] = c->r[3]; state[2] = c->r[6]; state[3] = c->r[7];
    for (k = 0; k < 7; k++) frame_[slots[k] / 4 - 5] = rd32(c->r[4] + slots[k]), wr32(c->r[4] + slots[k], saved[k]);
    for (k = 5; k < 9; k++) swap(arrays[k].at + from_ * arrays[k].size, (OUT_MAX - from_) * arrays[k].size);
    *c = at;
    open_tri = 1;
    if (ended) until = -1;
    c->r[2] = 0;
    if (!ended && until == (int)rd32(c->r[4] + 0x28)) open_tri = 0;     /* odd one right away */
}
void ground_triangles_done(CPU *c) {
    static unsigned groups;
    if (open_tri) compare_triangles(c, 1);
    open_tri = 0;
    if (check > 0 && ++groups % 20000 == 0)
        plat_log("ground check: %u points, %u triangles compared, %u differences", checked_points, checked_tri, wrong),
        plat_log("ground check: lit points %u; largest: turned %g screen %g light %g flags %g/%g (%u) pos %g colour %g uv %g %g", lit_points,
                 worst[0], worst[1], worst[2], worst[3], worst[4], flags_off, worst[5], worst[6], worst[7], worst[8]);
}
/* the second route, compared the same way */
static int open_b, open_tri_b, ended_b;
static uint32_t want_b[5], guess_b[40000];
static unsigned checked_b, checked_tri_b;
static const uint8_t kinds_b[] = {0, 2, 3, 5, 6, 7};
void ground_points_b(CPU *c) {
    int k, a = (int)rd32(c->r[4] + 0x20), n = (int16_t)rd16(rd32(c->r[4] + 0x40) + 2);
    if (original()) { c->r[2] = 0; return; }
    if (!checking()) { points_b(c); c->r[2] = 1; return; }
    test_lights(c);
    from_ = a; n_ = n;
    for (k = 0; k < 6; k++) keep(arrays[kinds_b[k]].at + a * arrays[kinds_b[k]].size, n * arrays[kinds_b[k]].size);
    points_b(c);
    for (k = 0; k < 6; k++) swap(arrays[kinds_b[k]].at + a * arrays[kinds_b[k]].size, n * arrays[kinds_b[k]].size);
    open_b = 1;
    c->r[2] = 0;
}
void ground_points_b_done(CPU *c) {
    int k;
    if (!open_b) return;
    open_b = 0;
    checked_b += n_;
    if (rd32(c->r[4] + 0x98)) lit_points += n_;
    for (k = 0; k < 6; k++) alike(kinds_b[k], arrays[kinds_b[k]].at + from_ * arrays[kinds_b[k]].size, n_ * arrays[kinds_b[k]].size);
}
static void compare_b(CPU *c) {
    uint32_t sp = c->r[4], from = want_b[3], bytes = want_b[1] - from;
    open_tri_b = 0;
    checked_tri_b += bytes / 6;
    if (rd32(sp + 0x48) != want_b[1] || rd32(sp + 0x44) != want_b[2] || memcmp(guess_b, HOST(from), bytes))
        if (wrong++ < 20) plat_log("GROUND DIFFERS: second route triangles %x %x, %x %x", rd32(sp + 0x48), want_b[1], rd32(sp + 0x44), want_b[2]);
}
void ground_triangles_b(CPU *c) {
    CPU at;
    uint32_t sp = c->r[4], old[4];
    if (original()) { c->r[2] = 0; return; }
    if (!checking()) { c->r[2] = triangles_b(c); return; }
    c->r[2] = 0;
    if (open_tri_b) {
        if (!ended_b && rd32(sp + 0x28) == want_b[0]) compare_b(c);     /* the original now cuts this one */
        return;
    }
    at = *c;
    old[0] = rd32(sp + 0x28); old[1] = rd32(sp + 0x48); old[2] = rd32(sp + 0x44); old[3] = rd32(sp + 0x64);
    ended_b = triangles_b(c);
    want_b[0] = rd32(sp + 0x28); want_b[1] = rd32(sp + 0x48); want_b[2] = rd32(sp + 0x44); want_b[3] = old[1];
    memcpy(guess_b, HOST(old[1]), want_b[1] - old[1]);
    memset(HOST(old[1]), 0xEE, want_b[1] - old[1]);
    wr32(sp + 0x28, old[0]); wr32(sp + 0x48, old[1]); wr32(sp + 0x44, old[2]); wr32(sp + 0x64, old[3]);
    *c = at;
    c->r[2] = 0;
    open_tri_b = ended_b || want_b[0] != old[0];
}
void ground_triangles_b_done(CPU *c) {
    static unsigned groups;
    if (open_tri_b) {
        if (!ended_b && wrong++ < 20) plat_log("GROUND DIFFERS: second route ended early");
        compare_b(c);
    }
    if (check > 0 && ++groups % 10000 == 0)
        plat_log("second route check: %u points, %u triangles compared, %u differences (lit %u); largest: turned %g screen %g light %g flags %g colour %g uv %g",
                 checked_b, checked_tri_b, wrong, lit_points, worst[0], worst[5], worst[2], worst[3], worst[6], worst[7]);
}
#endif
