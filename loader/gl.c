/* The game's OpenGL calls, forwarded to vitaGL on the Vita and to the PC's
 * OpenGL for testing. Guest pointers are translated with HOST(). */
#include "guest.h"
#include "glhost.h"
#include "jobs.h"
#include "sound.h"

#define API(name) static uint32_t api_##name(CPU *c)
/* stdcall doubles take two argument slots */
#define ARGD(i)   rdf64(c->r[ESP] + 4u + 4u * (i))
#define ARGB(i)   ((uint8_t)ARG(i))
#define ARGI(i)   ((GLint)ARG(i))
/* DO: draw what has been collected, then make the call. KEEP: the call does not affect
 * collected polygons. Both are dropped when there is no GL context (see gl_present). */
#define DO(name, ...) API(name) { (void)c; if (gl_ready) { flush(); __VA_ARGS__; } return 0; }
#define KEEP(name, ...) API(name) { (void)c; if (gl_ready) { __VA_ARGS__; } return 0; }

static int gl_ready;
static unsigned frames;

/* the game renders 640x480; stretch it over the whole screen */
#define GAME_W 640
#define GAME_H 480
static int sx(int v) { return v * PLAT_SCREEN_W / GAME_W; }
static int sy(int v) { return v * PLAT_SCREEN_H / GAME_H; }

typedef struct { int on; GLint size; GLenum type; GLsizei stride; uint32_t ptr; } Array;
static Array va, ca, ta[2];
static int unit;                        /* client texture unit, as the game sees it */
static uint32_t server, bound[2];       /* texture unit being set up, texture on each */
static uint32_t color = 0xffffffffu;    /* current colour, r in the low byte */
static void note_format(const char *what, uint32_t internal, uint32_t format, uint32_t type);

static int type_size(GLenum t) {
    return t == GL_UNSIGNED_BYTE || t == GL_BYTE ? 1 : t == GL_SHORT || t == GL_UNSIGNED_SHORT ? 2
           : t == 0x140A /* GL_DOUBLE */ ? 8 : 4;
}
static uint32_t stride_of(const Array *a) {
    return a->stride ? (uint32_t)a->stride : (uint32_t)(a->size * type_size(a->type));
}
static uint32_t element(const Array *a, uint32_t i) { return a->ptr + i * stride_of(a); }

/* ---- collected polygons ----
 * The game sends the world one polygon per draw call, about 500 a frame, repeating most
 * settings each time. A draw call costs the Vita far more than a polygon does, so
 * polygons are collected and drawn together when a setting really changes. The order
 * is kept, so the picture is the same.
 *
 * The game projects its own vertices and passes texture coordinates as (s, t, r, q) with
 * q = 1/depth. vitaGL reads only s and t. Same picture without q: position (x, y, z, 1)
 * times 1/q, and s/q, t/q. */
#define MAX_VERTS 16384
#define MAX_INDEX 49152
static float b_pos[MAX_VERTS * 4], b_tex[2][MAX_VERTS * 2];
static uint32_t b_col[MAX_VERTS];
static uint16_t b_idx[MAX_INDEX];
static uint32_t b_verts, b_index, b_key;        /* key: bit 0/1 = has texture coordinates 0/1 */
static uint32_t gl_client_unit, gl_server_unit, gl_arrays;      /* what GL is set to now */
static int textured[2];                 /* texturing switched on for each unit */
/* Coordinates only count while texturing is on: for plain shapes the game leaves junk in
 * them, and a junk q bent the loading bar into a triangle. */
#define HAS(u) (ta[u].on && textured[u])
static GlStats stats;

static void client_unit(uint32_t u) {
    if (gl_client_unit != u) glClientActiveTexture(u ? GL_TEXTURE1 : GL_TEXTURE0);
    gl_client_unit = u;
}
static void server_unit(void) {
    if (gl_server_unit != server) glActiveTexture(server ? GL_TEXTURE1 : GL_TEXTURE0);
    gl_server_unit = server;
}

static void flush(void) {
    uint32_t want, change, u, was = g_where;
    uint64_t t;
    if (!b_index) return;
    g_where = 1;                                /* 1 = in vitaGL */
    t = plat_us();
    want = 4 | b_key;                           /* 4: positions and colours */
    change = want ^ gl_arrays;
    if (change & 4) { glEnableClientState(GL_VERTEX_ARRAY); glEnableClientState(GL_COLOR_ARRAY); }
    for (u = 0; u < 2; u++) {
        if (!((change | want) >> u & 1)) continue;
        client_unit(u);
        if (change >> u & 1) {
            if (want >> u & 1) glEnableClientState(GL_TEXTURE_COORD_ARRAY);
            else glDisableClientState(GL_TEXTURE_COORD_ARRAY);
        }
        if (want >> u & 1) glTexCoordPointer(2, GL_FLOAT, 0, b_tex[u]);
    }
    gl_arrays = want;
    /* set every pointer every time: vitaGL (reload_ffp_shaders) mixes up the colours and the
     * second texture's coordinates when the colour pointer was not set since the last draw */
    glVertexPointer(4, GL_FLOAT, 0, b_pos);
    glColorPointer(4, GL_UNSIGNED_BYTE, 0, b_col);
    glDrawElements(GL_TRIANGLES, (GLsizei)b_index, GL_UNSIGNED_SHORT, b_idx);
    stats.jobs++;
    stats.verts += b_verts;
    b_verts = b_index = 0;
    stats.us += (uint32_t)(plat_us() - t);
    g_where = was;
}

/* make room for a draw; returns 0 if it can never fit */
static int reserve(uint32_t key, uint32_t verts, uint32_t index) {
    if (verts > MAX_VERTS || index > MAX_INDEX) { note_format("too big to draw", verts, index, 0); return 0; }
    if (key != b_key || b_verts + verts > MAX_VERTS || b_index + index > MAX_INDEX) flush();
    b_key = key;
    return 1;
}

typedef struct {                        /* one draw's vertices, copied in shares by several cores */
    uint32_t base, count, first;
    int has0, has1, q0, q1, z;
    uint32_t vs, cs, ts, us, v, k, t, u;
} Copy;
#define COPY_PART 256
static void copy_vertices(const Copy *a, uint32_t i, uint32_t end) {
    float *pos = b_pos + (a->base + i) * 4, *t0 = b_tex[0] + (a->base + i) * 2, *t1 = b_tex[1] + (a->base + i) * 2;
    uint32_t *col = b_col + a->base;
    uint32_t vs = a->vs, cs = a->cs, ts = a->ts, us = a->us;
    uint32_t v = a->v + i * vs, k = a->k + i * cs, t = a->t + i * ts, u = a->u + i * us;
    int has0 = a->has0, has1 = a->has1, q0 = a->q0, q1 = a->q1, z = a->z;
    for (; i < end; i++, v += vs, k += cs, t += ts, u += us, pos += 4, t0 += 2, t1 += 2) {
        float q = q0 ? rdf32(t + 12) : 1.0f, w = 1.0f, w1 = 1.0f;
        if (q != 1.0f && q > 1e-9f) w = 1.0f / q;
        pos[0] = rdf32(v) * w;
        pos[1] = rdf32(v + 4) * w;
        pos[2] = z ? rdf32(v + 8) * w : 0.0f;
        pos[3] = w;
        if (has0) { t0[0] = rdf32(t) * w; t0[1] = rdf32(t + 4) * w; }
        if (has1) {
            float p = q1 ? rdf32(u + 12) : 1.0f;
            if (p == q) w1 = w;
            else if (p > 1e-9f) w1 = 1.0f / p;
            t1[0] = rdf32(u) * w1;
            t1[1] = rdf32(u + 4) * w1;
        }
        col[i] = !ca.on ? color : ca.size == 4 ? rd32(k) : (rd8(k) | (uint32_t)rd8(k + 1) << 8 | (uint32_t)rd8(k + 2) << 16 | 0xff000000u);
    }
}

static void copy_part(const void *ctx, int part) {
    const Copy *a = (const Copy *)ctx;
    uint32_t i = (uint32_t)part * COPY_PART, end = i + COPY_PART;
    copy_vertices(a, i, end < a->count ? end : a->count);
}
static void add_vertices(uint32_t first, uint32_t count) {
    static Copy a;
    a.base = b_verts; a.count = count;
    a.has0 = HAS(0); a.has1 = HAS(1); a.q0 = a.has0 && ta[0].size == 4; a.q1 = a.has1 && ta[1].size == 4; a.z = va.size > 2;
    a.vs = stride_of(&va); a.cs = stride_of(&ca); a.ts = stride_of(&ta[0]); a.us = stride_of(&ta[1]);
    a.v = element(&va, first); a.k = element(&ca, first); a.t = element(&ta[0], first); a.u = element(&ta[1], first);
    b_verts += count;
    if (count < 2 * COPY_PART) copy_vertices(&a, 0, count);
    else jobs_run(copy_part, &a, (int)((count + COPY_PART - 1) / COPY_PART));
}

/* the array layouts the game uses; anything else is reported, not drawn wrongly */
static int usable(void) {
    int ok = va.on && va.type == GL_FLOAT && (!ca.on || ca.type == GL_UNSIGNED_BYTE)
        && (!ta[0].on || (ta[0].type == GL_FLOAT && ta[0].size >= 2)) && (!ta[1].on || (ta[1].type == GL_FLOAT && ta[1].size >= 2));
    if (!ok) note_format("array layout not supported", va.type << 16 | ca.type, ta[0].type << 16 | ta[1].type,
                         (uint32_t)va.size << 12 | (uint32_t)ca.size << 8 | (uint32_t)ta[0].size << 4 | (uint32_t)ta[1].size);
    return ok;
}

/* add count vertices of a primitive as triangles; index = 0: consecutive vertices */
static void draw(uint32_t mode, uint32_t first, uint32_t count, const uint16_t *index) {
    uint32_t lo = first, n = count, i, base, tris;
    uint16_t *out;
    stats.asked++;
    if (count < 3 || !usable()) return;
    if (index) {
        uint32_t hi = 0;
        for (lo = 0xffff, i = 0; i < count; i++) {
            if (index[i] < lo) lo = index[i];
            if (index[i] > hi) hi = index[i];
        }
        n = hi - lo + 1;
    }
    tris = mode == GL_TRIANGLES ? count / 3 : mode == GL_QUADS ? count / 4 * 2 : count - 2;
    if (!reserve((uint32_t)(HAS(0) | HAS(1) << 1), n, tris * 3)) return;
    base = b_verts;
    add_vertices(lo, n);
    out = b_idx + b_index;
#define V(i) (uint16_t)(base + (index ? index[i] - lo : (i)))
#define TRI(a, b, d) (*out++ = V(a), *out++ = V(b), *out++ = V(d))
    switch (mode) {
    case GL_TRIANGLES: for (i = 0; i + 2 < count; i += 3) TRI(i, i + 1, i + 2); break;
    case GL_QUADS: for (i = 0; i + 3 < count; i += 4) { TRI(i, i + 1, i + 2); TRI(i, i + 2, i + 3); } break;
    case GL_TRIANGLE_STRIP: for (i = 0; i + 2 < count; i++) { if (i & 1) TRI(i + 1, i, i + 2); else TRI(i, i + 1, i + 2); } break;
    case GL_TRIANGLE_FAN:
    case GL_POLYGON: for (i = 1; i + 1 < count; i++) TRI(0, i, i + 1); break;
    default: note_format("primitive not supported", mode, count, 0);
    }
#undef TRI
#undef V
    b_index = (uint32_t)(out - b_idx);
}

static Array *array_for(GLenum cap) {
    return cap == GL_VERTEX_ARRAY ? &va : cap == GL_COLOR_ARRAY ? &ca
           : cap == GL_TEXTURE_COORD_ARRAY ? &ta[unit] : 0;
}
API(glEnableClientState) { Array *a = array_for(ARG(0)); if (a) a->on = 1; return 0; }
API(glDisableClientState) { Array *a = array_for(ARG(0)); if (a) a->on = 0; return 0; }
static void set_array(Array *a, CPU *c) {
    a->size = ARGI(0); a->type = ARG(1); a->stride = ARGI(2); a->ptr = ARG(3);
}
API(glVertexPointer) { set_array(&va, c); return 0; }
API(glColorPointer) { set_array(&ca, c); return 0; }
API(glTexCoordPointer) { set_array(&ta[unit], c); return 0; }
API(glClientActiveTextureARB) { unit = ARG(0) == GL_TEXTURE1; return 0; }
API(glActiveTextureARB) { server = ARG(0) == GL_TEXTURE1; return 0; }
KEEP(glDrawArrays, draw(ARG(0), ARG(1), ARG(2), 0))
KEEP(glDrawElements, if (ARG(2) == GL_UNSIGNED_SHORT) draw(ARG(0), 0, ARG(1), (const uint16_t *)HOST(ARG(3)));
     else note_format("index type not supported", ARG(2), 0, 0))
/* one polygon of the see-through things (fire.c), texture on the first unit */
void gl_fan(uint32_t pos, uint32_t tex, uint32_t col, uint32_t count) {
    if (!gl_ready) return;
    unit = 0; server = 0;
    ta[0].size = 4; ta[0].type = GL_FLOAT; ta[0].stride = 0; ta[0].ptr = tex;
    va.size = 3; va.type = GL_FLOAT; va.stride = 0; va.ptr = pos;
    ca.size = 4; ca.type = GL_UNSIGNED_BYTE; ca.stride = 0; ca.ptr = col;
    draw(GL_POLYGON, 0, count, 0);
}
API(glRecti) {
    float x0 = (float)ARGI(0), y0 = (float)ARGI(1), x1 = (float)ARGI(2), y1 = (float)ARGI(3), *p;
    static const uint16_t quad[6] = {0, 1, 2, 0, 2, 3};
    int i;
    if (!gl_ready || !reserve(0, 4, 6)) return 0;
    stats.asked++;
    p = b_pos + b_verts * 4;
    for (i = 0; i < 4; i++, p += 4) {
        p[0] = i == 1 || i == 2 ? x1 : x0;
        p[1] = i >= 2 ? y1 : y0;
        p[2] = 0;
        p[3] = 1;
        b_col[b_verts + i] = color;
    }
    for (i = 0; i < 6; i++) b_idx[b_index++] = (uint16_t)(b_verts + quad[i]);
    b_verts += 4;
    return 0;
}

/* one vertex at a time: rare, passed straight on. vitaGL has no glArrayElement. */
static float per_q(const Array *a, uint32_t p) {
    float q = a->size == 4 ? rdf32(p + 12) : 1.0f;
    return q > 1e-9f ? 1.0f / q : 1.0f;
}
API(glArrayElement) {
    uint32_t i = ARG(0), p;
    if (!gl_ready) return 0;
    if (ca.on) {
        p = element(&ca, i);
        glColor4ub(rd8(p), rd8(p + 1), rd8(p + 2), ca.size == 4 ? rd8(p + 3) : 255);
    }
    if (ta[0].on) { p = element(&ta[0], i); float w = per_q(&ta[0], p); glMultiTexCoord2f(GL_TEXTURE0, rdf32(p) * w, rdf32(p + 4) * w); }
    if (ta[1].on) { p = element(&ta[1], i); float w = per_q(&ta[1], p); glMultiTexCoord2f(GL_TEXTURE1, rdf32(p) * w, rdf32(p + 4) * w); }
    if (va.on) {
        p = element(&va, i);
        glVertex3f(rdf32(p), rdf32(p + 4), va.size > 2 ? rdf32(p + 8) : 0.0f);
    }
    return 0;
}
DO(glBegin, note_format("draw begin", ARG(0), 0, 0); glBegin(ARG(0)))
KEEP(glEnd, glEnd())
KEEP(glVertex3f, glVertex3f(ARGF(0), ARGF(1), ARGF(2)))
KEEP(glVertex2i, glVertex2i(ARGI(0), ARGI(1)))
KEEP(glMultiTexCoord2fARB, glMultiTexCoord2f(ARG(0), ARGF(1), ARGF(2)))
KEEP(glColor4ub, color = ARGB(0) | (uint32_t)ARGB(1) << 8 | (uint32_t)ARGB(2) << 16 | (uint32_t)ARGB(3) << 24;
     glColor4ub(ARGB(0), ARGB(1), ARGB(2), ARGB(3)))
KEEP(glColor4ubv, color = rd32(ARG(0)); glColor4ubv((const GLubyte *)HOST(ARG(0))))

/* ---- settings: passed on only when they change ---- */
/* returns 1 (after drawing what was collected) if the value differs from the last one */
static int changed(uint32_t *slot, uint32_t v) {
    if (*slot == v) return 0;
    flush();
    *slot = v;
    return 1;
}
#define UNKNOWN 0xfffffffeu
static uint32_t caps[16][3], ncaps;         /* cap, unit, on */
static void set_cap(uint32_t cap, uint32_t on) {
    uint32_t u = cap == GL_TEXTURE_2D ? server : 0, i;
    for (i = 0; i < ncaps && !(caps[i][0] == cap && caps[i][1] == u); i++) {}
    if (i == ncaps && ncaps < 16) { caps[i][0] = cap; caps[i][1] = u; caps[i][2] = UNKNOWN; ncaps++; }
    if (i < 16) { if (!changed(&caps[i][2], on)) return; }
    else flush();
    if (cap == GL_TEXTURE_2D) { server_unit(); textured[server] = (int)on; }
    if (on) glEnable(cap); else glDisable(cap);
}
static uint32_t s_blend = UNKNOWN, s_alpha[2] = {UNKNOWN, UNKNOWN}, s_mask = UNKNOWN, s_depth = UNKNOWN, s_cull = UNKNOWN,
    s_env[2] = {UNKNOWN, UNKNOWN}, s_fogmode = UNKNOWN, s_fog[2] = {UNKNOWN, UNKNOWN}, s_fogcolor[4] = {UNKNOWN};
#define MAX_TEX 16384
static uint8_t tex_param[MAX_TEX][4];       /* last value of the two filters and two wraps, 0 = unknown */
static uint16_t tex_w[MAX_TEX], tex_h[MAX_TEX];

KEEP(glEnable, set_cap(ARG(0), 1))
KEEP(glDisable, set_cap(ARG(0), 0))
KEEP(glBlendFunc, if (changed(&s_blend, ARG(0) << 16 | ARG(1))) glBlendFunc(ARG(0), ARG(1)))
KEEP(glAlphaFunc, if (changed(&s_alpha[0], ARG(0)) | changed(&s_alpha[1], ARG(1))) glAlphaFunc(ARG(0), ARGF(1)))
KEEP(glDepthMask, if (changed(&s_mask, ARGB(0))) glDepthMask(ARGB(0)))
KEEP(glDepthFunc, if (changed(&s_depth, ARG(0))) glDepthFunc(ARG(0)))
KEEP(glCullFace, if (changed(&s_cull, ARG(0))) glCullFace(ARG(0)))
KEEP(glHint, glHint(ARG(0), ARG(1)))
DO(glClear, glClear(ARG(0)))
KEEP(glClearDepth, glClearDepth(ARGD(0)))
DO(glDepthRange, glDepthRange(ARGD(0), ARGD(2)))
DO(glMatrixMode, glMatrixMode(ARG(0)))
DO(glLoadIdentity, glLoadIdentity())
DO(glPushMatrix, glPushMatrix())
DO(glOrtho, glOrtho(ARGD(0), ARGD(2), ARGD(4), ARGD(6), ARGD(8), ARGD(10)))
DO(glViewport, glViewport(sx(ARGI(0)), sy(ARGI(1)), sx(ARGI(2)), sy(ARGI(3))))
DO(gluPerspective, plat_perspective(ARGD(0), ARGD(2), ARGD(4), ARGD(6)))
DO(gluLookAt, plat_look_at(ARGD(0), ARGD(2), ARGD(4), ARGD(6), ARGD(8), ARGD(10), ARGD(12), ARGD(14), ARGD(16)))
API(glTexEnvi) {
    if (!gl_ready) return 0;
    if (ARG(1) == 0x2200 && !changed(&s_env[server], ARG(2))) return 0;
    flush();
    server_unit();
    glTexEnvi(ARG(0), ARG(1), ARGI(2));
    return 0;
}
API(glTexParameteri) {
    uint32_t id = bound[server], n = ARG(1) - 0x2800u, v = ARG(2);    /* 0x2800..0x2803: filters, wraps */
    uint8_t code = (uint8_t)((v & 0x3f) | (v >> 8 & 3) << 6);         /* distinct for 0x26xx/0x27xx/0x29xx/0x81xx */
    if (!gl_ready) return 0;
    if (id < MAX_TEX && n < 4) {
        if (tex_param[id][n] == code + 0 && code) return 0;
        tex_param[id][n] = code;
    }
    flush();
    server_unit();
    glTexParameteri(ARG(0), ARG(1), ARGI(2));
    plat_tex_filter(id);
    return 0;
}
KEEP(glFogi, if (ARG(0) != 0x0B65 || changed(&s_fogmode, ARG(1))) { flush(); glFogi(ARG(0), ARGI(1)); })
/* The game's fog limits are in its own depth, z = 1/(70 * distance), falling with distance.
 * vitaGL's shader takes window depth times w, which for these vertices is
 * (0.5 - 0.5 z) / (70 z) = (1/z - 1) / 140, so convert the limits to that. Both ends are
 * exact; in between the fade follows distance instead of 1/distance. */
API(glFogf) {
    float v = ARGF(1);
    uint32_t end = ARG(0) - 0x0B63u;            /* 0 = start, 1 = end */
    if (!gl_ready || (end < 2 && !changed(&s_fog[end], ARG(1)))) return 0;
    flush();
#ifdef __vita__
    if (end < 2 && v < 1.0f) v = v > 1e-6f ? (1.0f / v - 1.0f) / 140.0f : 1e4f;
#endif
    glFogf(ARG(0), v);
    return 0;
}
API(glFogfv) {
    int i, diff = ARG(0) != 0x0B66;
    if (!gl_ready) return 0;
    for (i = 0; i < 4 && !diff; i++) diff = s_fogcolor[i] != rd32(ARG(1) + 4 * i);
    if (!diff) return 0;
    flush();
    for (i = 0; i < 4 && ARG(0) == 0x0B66; i++) s_fogcolor[i] = rd32(ARG(1) + 4 * i);
    glFogfv(ARG(0), (const GLfloat *)HOST(ARG(1)));
    return 0;
}
KEEP(glBindTexture, if (changed(&bound[server], ARG(1))) { server_unit(); glBindTexture(ARG(0), ARG(1)); })
KEEP(glPixelStorei, glPixelStorei(ARG(0), ARGI(1)))
API(glDeleteTextures) {
    uint32_t i, id;
    if (!gl_ready) return 0;
    flush();
    for (i = 0; i < ARG(0); i++) {
        id = rd32(ARG(1) + 4 * i);
        if (id < MAX_TEX) memset(tex_param[id], 0, 4);
        if (bound[0] == id) bound[0] = UNKNOWN;
        if (bound[1] == id) bound[1] = UNKNOWN;
    }
    glDeleteTextures(ARGI(0), (const GLuint *)HOST(ARG(1)));
    return 0;
}
DO(glFinish, glFinish())
KEEP(glReadBuffer, (void)0)
DO(glReadPixels, glReadPixels(sx(ARGI(0)), sy(ARGI(1)), ARGI(2), ARGI(3), ARG(4), ARG(5), HOST(ARG(6))))

static void note_format(const char *what, uint32_t internal, uint32_t format, uint32_t type) {
    static uint32_t seen[160][4];
    static int n;
    int i;
    for (i = 0; i < n; i++)
        if (seen[i][0] == internal && seen[i][1] == format && seen[i][2] == type && seen[i][3] == (uint32_t)(size_t)what) return;
    if (n == 160) return;
    seen[n][0] = internal; seen[n][1] = format; seen[n][2] = type; seen[n][3] = (uint32_t)(size_t)what; n++;
    plat_log("%s: internal %x, format %x, type %x", what, internal, format, type);
}
API(glTexImage2D) {
    note_format("texture format", ARG(2), ARG(6), ARG(7));
    if (ARG(1)) note_format("smaller copies (mipmaps)", ARG(1), ARG(3), ARG(4));
    if (!ARG(1) && bound[server] < MAX_TEX) {
        tex_w[bound[server]] = (uint16_t)ARG(3);
        tex_h[bound[server]] = (uint16_t)ARG(4);
    }
    if (!gl_ready) return 0;
    flush();
    server_unit();
    if (!ARG(1) && bound[server] < MAX_TEX) memset(tex_param[bound[server]], 0, 4);
    plat_tex_image(bound[server], ARGI(1), ARGI(2), ARGI(3), ARGI(4), ARG(6), ARG(7), ARG(8) ? HOST(ARG(8)) : 0);
    return 0;
}
API(glTexSubImage2D) {
    note_format("texture update", ARG(1), ARG(6), ARG(7));
    /* the game tries this even when its picture is bigger than the texture, and relies on
     * the driver refusing; vitaGL would write past the end of the texture */
    if (bound[server] < MAX_TEX && (ARGI(2) < 0 || ARGI(3) < 0
        || ((uint32_t)ARGI(2) + ARG(4)) << ARG(1) > tex_w[bound[server]]
        || ((uint32_t)ARGI(3) + ARG(5)) << ARG(1) > tex_h[bound[server]])) return 0;
    if (!gl_ready) return 0;
    flush();
    server_unit();
    glTexSubImage2D(ARG(0), ARGI(1), ARGI(2), ARGI(3), ARGI(4), ARGI(5), ARG(6), ARG(7), HOST(ARG(8)));
    plat_tex_changed(bound[server]);
    return 0;
}

GlStats plat_take_stats(void) { GlStats s = stats; memset(&stats, 0, sizeof stats); return s; }

API(wglCreateContext) { (void)c; jobs_start(); gl_ready = plat_gl_init(); return 0x300; }

API(SwapBuffers) {
    sound_timers(c);        /* music goes on in loading screens too */
    ++frames;
    {
        extern volatile uint32_t g_pictures;
        g_pictures = frames;
    }
#ifndef __vita__
    /* test of the hang report: SUMMONER_HANG=<picture> */
    if (getenv("SUMMONER_HANG") && frames == (unsigned)atoi(getenv("SUMMONER_HANG"))) Sleep(9500);
#endif
    if (frames == 1) io_report("start to frame 1");
    if (frames == 2) io_report("frame 1 to frame 2");
    if (frames == 10) io_report("frame 2 to frame 10");
    jobs_end();
    if (gl_ready) {
        uint32_t was = g_where;
        flush();
        g_where = 2;                            /* 2 = waiting for the next frame */
        plat_gl_present(frames);
        g_where = was;
    }
    if (frames == 1 || frames % 100 == 0)
        plat_log("frame %u presented%s", frames, gl_ready ? "" : " (not drawn: no graphics context)");
    return 1;
}

#define E(name) {#name, api_##name}
const Api g_api_gl[] = {
    E(glEnableClientState), E(glDisableClientState), E(glVertexPointer), E(glColorPointer),
    E(glTexCoordPointer), E(glClientActiveTextureARB), E(glActiveTextureARB), E(glMultiTexCoord2fARB),
    E(glArrayElement), E(glBegin), E(glEnd), E(glVertex3f), E(glVertex2i), E(glColor4ub),
    E(glColor4ubv), E(glRecti), E(glDrawArrays), E(glDrawElements), E(glEnable), E(glDisable),
    E(glBlendFunc), E(glAlphaFunc), E(glDepthMask), E(glDepthFunc), E(glCullFace), E(glHint),
    E(glClear), E(glClearDepth), E(glDepthRange), E(glMatrixMode), E(glLoadIdentity),
    E(glPushMatrix), E(glOrtho), E(glViewport), E(gluPerspective), E(gluLookAt), E(glTexEnvi),
    E(glTexParameteri), E(glFogi), E(glFogf), E(glFogfv), E(glBindTexture), E(glPixelStorei),
    E(glDeleteTextures), E(glFinish), E(glReadBuffer), E(glReadPixels), E(glTexImage2D),
    E(glTexSubImage2D), E(wglCreateContext), E(SwapBuffers),
    {0, 0}
};

/* average time of each stage of a frame since the last call, as text */
void plat_log_stages(unsigned frames) {
    extern uint32_t g_stage_us[];
    extern const char *const g_stage_name[];
    char line[512];
    int i, n = 0;
    for (i = 0; g_stage_name[i]; i++) {
        n += snprintf(line + n, sizeof line - n, "%s%s %u", i ? ", " : "", g_stage_name[i], (unsigned)(g_stage_us[i] / frames));
        g_stage_us[i] = 0;
    }
    plat_log("    stages, us per frame: %s", line);
    jobs_report(frames);
    sound_report(frames);
}

#ifdef MOVIES
#include "movie.h"
/* The game caches texture units and GL settings. Restore these before handing
 * control back, including settings the next game frame may omit as redundant. */
static GLuint movie_tex[3];
static unsigned movie_index;
static GLint movie_mode;
static GLint movie_view[4];
static GLfloat movie_clear[4];
int movie_begin(void) {
    if (!gl_ready) return 0;
    flush();
    glFinish();
    /* none of the game's arrays while the movie draws; the next flush() sets them up again */
    client_unit(1); glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    client_unit(0); glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    glDisableClientState(GL_VERTEX_ARRAY); glDisableClientState(GL_COLOR_ARRAY);
    gl_arrays=0;
    movie_index=0;
    glGenTextures(3,movie_tex);
    if (!movie_tex[0] || !movie_tex[1] || !movie_tex[2]) {
        glDeleteTextures(3,movie_tex);
        return 0;
    }
    movie_mode=GL_MODELVIEW;
    movie_view[0]=movie_view[1]=0;
    movie_view[2]=PLAT_SCREEN_W; movie_view[3]=PLAT_SCREEN_H;
    glGetIntegerv(GL_MATRIX_MODE,&movie_mode);
    glGetIntegerv(GL_VIEWPORT,movie_view);
    glGetFloatv(GL_COLOR_CLEAR_VALUE,movie_clear);
    glActiveTexture(GL_TEXTURE1); glDisable(GL_TEXTURE_2D);
    glActiveTexture(GL_TEXTURE0); glEnable(GL_TEXTURE_2D);
    glTexEnvi(GL_TEXTURE_ENV,GL_TEXTURE_ENV_MODE,GL_REPLACE);
    glDisable(GL_FOG); glDisable(GL_DEPTH_TEST); glDisable(GL_CULL_FACE);
    glDisable(GL_ALPHA_TEST); glDisable(GL_BLEND); glDisable(GL_SCISSOR_TEST);
    glMatrixMode(GL_PROJECTION); glPushMatrix(); glLoadIdentity();
    glMatrixMode(GL_MODELVIEW); glPushMatrix(); glLoadIdentity();
    glViewport(117,0,726,544);
    glClearColor(0,0,0,1);
    glColor4ub(255,255,255,255);
    return 1;
}
void movie_present(const uint8_t *rgba) {
    extern volatile uint32_t g_pictures;
    extern unsigned g_frame;
    glBindTexture(GL_TEXTURE_2D,movie_tex[movie_index%3]);
    if (movie_index++<3) {
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA,640,480,0,GL_RGBA,GL_UNSIGNED_BYTE,rgba);
    } else glTexSubImage2D(GL_TEXTURE_2D,0,0,0,640,480,GL_RGBA,GL_UNSIGNED_BYTE,rgba);
    glClear(GL_COLOR_BUFFER_BIT);
    glBegin(GL_TRIANGLE_STRIP);
    glTexCoord2f(0,0); glVertex3f(-1,1,0);
    glTexCoord2f(0,1); glVertex3f(-1,-1,0);
    glTexCoord2f(1,0); glVertex3f(1,1,0);
    glTexCoord2f(1,1); glVertex3f(1,-1,0);
    glEnd();
    vglSwapBuffers(GL_FALSE);
    ++g_pictures;
    ++g_frame;      /* for scripted tests; the game's next picture sets it back */
}
void movie_end(void) {
    glFinish();
    glBindTexture(GL_TEXTURE_2D,bound[0]==UNKNOWN?0:bound[0]);
    glDeleteTextures(3,movie_tex);
    glTexEnvi(GL_TEXTURE_ENV,GL_TEXTURE_ENV_MODE,s_env[0]==UNKNOWN?GL_MODULATE:s_env[0]);
    glDisable(GL_TEXTURE_2D);
    for (unsigned i=0;i<ncaps;i++) {
        if(caps[i][0]==GL_TEXTURE_2D) glActiveTexture(GL_TEXTURE0+caps[i][1]);
        if(caps[i][2]) glEnable(caps[i][0]); else glDisable(caps[i][0]);
    }
    glActiveTexture(GL_TEXTURE0+gl_server_unit);
    glClientActiveTexture(GL_TEXTURE0+gl_client_unit);
    glMatrixMode(GL_MODELVIEW); glPopMatrix();
    glMatrixMode(GL_PROJECTION); glPopMatrix(); glMatrixMode(movie_mode);
    glViewport(movie_view[0],movie_view[1],movie_view[2],movie_view[3]);
    glClearColor(movie_clear[0],movie_clear[1],movie_clear[2],movie_clear[3]);
    glColor4ubv((const GLubyte*)&color);
    gl_arrays=0;
}
#endif
