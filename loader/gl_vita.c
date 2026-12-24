/* vitaGL backend. vitaGL compiles its shaders on the console, which needs
 * Sony's libshacccg.suprx dumped from your own Vita. */
#include <math.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#include "guest.h"
#include "glhost.h"

#define FRAME_US 33333u      /* locked 30 FPS */
/* scratch memory for glBegin/glRecti drawing; zero crashes on real hardware */
#define LEGACY_POOL (8 * 1024 * 1024)

static int have(const char *path) {
    SceIoStat st;
    return sceIoGetstat(path, &st) >= 0;
}

int plat_gl_init(void) {
    static int done;
    if (done) return 1;
    if (!have("ur0:data/libshacccg.suprx") && !have("ur0:data/external/libshacccg.suprx")) {
        plat_log("libshacccg.suprx not found in ur0:data: running WITHOUT graphics");
        return 0;
    }
    vglInitExtended(LEGACY_POOL, PLAT_SCREEN_W, PLAT_SCREEN_H, 16 * 1024 * 1024, SCE_GXM_MULTISAMPLE_NONE);
    vglWaitVblankStart(GL_TRUE);
    plat_log("vitaGL ready; free video memory %u KB", (unsigned)(vglMemFree(VGL_MEM_VRAM) / 1024));
    done = 1;
    return 1;
}

/* keep a few frames as raw RGB (bottom row first) so the picture can be checked
 * from the PC, both in the emulator and over FTP from a console */
static void save_frame(unsigned frame) {
    static uint8_t rgba[PLAT_SCREEN_W * PLAT_SCREEN_H * 4];
    char path[256];
    unsigned i;
    FILE *f;
    if (frame != 10 && frame != 300 && frame != 1800) return;
    glReadPixels(0, 0, PLAT_SCREEN_W, PLAT_SCREEN_H, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    for (i = 0; i < PLAT_SCREEN_W * PLAT_SCREEN_H; i++) memmove(rgba + 3 * i, rgba + 4 * i, 3);
    snprintf(path, sizeof path, "%s/frame%05u.rgb", g_user_dir, frame);
    f = fopen(path, "wb");
    if (f) {
        fwrite(rgba, 1, PLAT_SCREEN_W * PLAT_SCREEN_H * 3, f);
        fclose(f);
        plat_log("saved %s", path);
    }
}

/* every 300 frames, say how long the game took and what limits the rate */
static uint64_t swap_us;        /* time in vglSwapBuffers: high when the GPU is behind */
static void report(unsigned frame, uint64_t busy) {
    GlStats g;
    static uint64_t total, worst, since;
    uint64_t now = plat_us();
    total += busy;
    if (busy > worst) worst = busy;
    if (frame % 300) return;
    plat_log("%s frame %u: avg %u us, worst %u us of %u us budget; free video memory %u KB",
             total / 300 > FRAME_US ? "[CPU-bound or GPU-bound: not separated yet]" : "[within budget]", frame,
             (unsigned)(total / 300), (unsigned)worst, FRAME_US, (unsigned)(vglMemFree(VGL_MEM_VRAM) / 1024));
    if (since)
        plat_log("actual rate over the last 300 frames: %u.%02u FPS", (unsigned)(300000000u / (now - since)),
                 (unsigned)(30000000000ull / (now - since) % 100));
    since = now;
    g = plat_take_stats();
    plat_log("    per frame: game code %u us, drawing calls %u us (%u asked, %u made, %u vertices), waiting for the GPU %u us; "
             "clocks CPU %d GPU %d MHz", (unsigned)((total - g.us) / 300), g.us / 300, g.asked / 300, g.jobs / 300, g.verts / 300,
             (unsigned)(swap_us / 300), scePowerGetArmClockFrequency(), scePowerGetGpuClockFrequency());
    plat_log_stages(300);
    plat_raise_clock();
    swap_us = 0;
    total = worst = 0;
}

extern unsigned g_frame;
int g_scripted;      /* a scripted test run: keep pictures (each one stalls the game) */

void plat_gl_present(unsigned frame) {
    g_frame = frame;
    static uint64_t next;
    uint64_t now;
    static uint64_t started;
    if (started) report(frame, plat_us() - started);
    if (g_scripted) save_frame(frame);
    now = plat_us();
    vglSwapBuffers(GL_FALSE);
    swap_us -= now;
    now = plat_us();
    swap_us += now;
    if (next > now) sceKernelDelayThread((SceUInt)(next - now));
    next = (next + FRAME_US > now ? next : now) + FRAME_US;
    started = plat_us();
}

void plat_perspective(double fovy, double aspect, double zn, double zf) {
    double t = zn * tan(fovy * 3.14159265358979323846 / 360.0);
    glFrustum(-t * aspect, t * aspect, -t, t, zn, zf);
}

void plat_look_at(double ex, double ey, double ez, double cx, double cy, double cz,
                  double ux, double uy, double uz) {
    gluLookAt(ex, ey, ez, cx, cy, cz, ux, uy, uz);
}

/* vitaGL drops the mipmaps it is given and rebuilds the chain with the GPU's downscaler
 * on every call. Store the game's own levels instead: when the first one arrives, make
 * the texture's memory big enough for the whole chain, then write each level in place.
 * Levels follow one another, rows aligned to 8 pixels (as in gpu_alloc_mipmaps). */
#define MAX_TEX 16384
static uint8_t levels[MAX_TEX];                 /* mipmap count we stored, 0 = none */
static uint8_t first_level[1024 * 1024];        /* last level 0, kept in ordinary memory */
static unsigned first_id, first_w, first_h, first_format;

static unsigned stored_bpp(SceGxmTexture *t) {
    switch (sceGxmTextureGetFormat(t) & 0x9F000000u) {
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8U8: return 4;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8U8U8: return 3;
    }
    return 0;
}
static unsigned row(unsigned w) { return w < 8 ? 8 : (w + 7) & ~7u; }

static void store_level(uint8_t *dst, unsigned bpp, unsigned w, unsigned h, unsigned in, const uint8_t *src) {
    unsigned x, y;
    for (y = 0; y < h; y++, dst += row(w) * bpp, src += w * in) {
        if (in == bpp) { memcpy(dst, src, w * in); continue; }
        for (x = 0; x < w; x++) {
            memcpy(dst + x * bpp, src + x * in, 3);
            if (bpp == 4) dst[x * 4 + 3] = 255;
        }
    }
}

void plat_tex_filter(unsigned id) {             /* vitaGL resets the count to its own idea */
    SceGxmTexture *t;
    if (id < MAX_TEX && levels[id] && (t = vglGetGxmTexture(GL_TEXTURE_2D))) sceGxmTextureSetMipmapCount(t, levels[id]);
}
void plat_tex_changed(unsigned id) {            /* vitaGL may have moved level 0 alone */
    SceGxmTexture *t;
    if (id < MAX_TEX && levels[id] && (t = vglGetGxmTexture(GL_TEXTURE_2D))) sceGxmTextureSetMipmapCount(t, 1);
    if (id < MAX_TEX) levels[id] = 0;
}

void plat_tex_image(unsigned id, GLint level, GLint internal, GLsizei w, GLsizei h, GLenum format, GLenum type,
                    const void *data) {
    unsigned in = format == GL_RGBA ? 4 : 3, tw = first_w, th = first_h, rows, bpp;
    int simple = type == GL_UNSIGNED_BYTE && (format == GL_RGB || format == GL_RGBA), i;
    uint8_t *dst;
    SceGxmTexture *t;
    if (level == 0) {
        glTexImage2D(GL_TEXTURE_2D, 0, internal, w, h, 0, format, type, data);
        if (id < MAX_TEX) levels[id] = 0;
        first_id = 0;
        if (simple && data && id < MAX_TEX && !(w & (w - 1)) && !(h & (h - 1)) && (size_t)w * h * in <= sizeof first_level) {
            memcpy(first_level, data, (size_t)w * h * in);
            first_id = id; first_w = w; first_h = h; first_format = format;
        }
        return;
    }
    if (!simple || !data || !id || id != first_id || format != first_format || level > 12) return;
    if (level == 1) {
        unsigned size = 0;
        for (;;) {
            size += row(tw) * th;
            if (tw <= 1 || th <= 1) break;
            tw /= 2; th /= 2;
        }
        rows = (size + row(first_w) - 1) / row(first_w);
        if (rows > 4096) return;
        glTexImage2D(GL_TEXTURE_2D, 0, internal, first_w, rows, 0, format, type, 0);
        t = vglGetGxmTexture(GL_TEXTURE_2D);
        bpp = t ? stored_bpp(t) : 0;
        if (!bpp) { glTexImage2D(GL_TEXTURE_2D, 0, internal, first_w, first_h, 0, format, type, first_level); first_id = 0; return; }
        sceGxmTextureSetHeight(t, first_h);
        store_level(vglGetTexDataPointer(GL_TEXTURE_2D), bpp, first_w, first_h, in, first_level);
        tw = first_w; th = first_h;
    }
    t = vglGetGxmTexture(GL_TEXTURE_2D);
    dst = vglGetTexDataPointer(GL_TEXTURE_2D);
    if (!t || !dst || !(bpp = stored_bpp(t))) return;
    for (i = 0; i < level; i++) {
        if (tw <= 1 || th <= 1) return;         /* the chain stops here */
        dst += row(tw) * th * bpp;
        tw /= 2; th /= 2;
    }
    if (tw != (unsigned)w || th != (unsigned)h) return;
    store_level(dst, bpp, w, h, in, data);
    levels[id] = level + 1;
    sceGxmTextureSetMipmapCount(t, level + 1);
}
