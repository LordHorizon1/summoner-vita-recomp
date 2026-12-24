/* PC test backend: draw into an off-screen 960x544 framebuffer and save chosen
 * frames as raw RGB, so the picture can be inspected without a window. */
#include <math.h>
#include <stdlib.h>
#include "guest.h"
#include "glhost.h"

typedef void (APIENTRY *PFN1)(GLenum);
typedef void (APIENTRY *PFN3F)(GLenum, float, float);
typedef void (APIENTRY *PFNGEN)(GLsizei, GLuint *);
typedef void (APIENTRY *PFNBIND)(GLenum, GLuint);
typedef void (APIENTRY *PFNSTORE)(GLenum, GLenum, GLsizei, GLsizei);
typedef void (APIENTRY *PFNATTACH)(GLenum, GLenum, GLenum, GLuint);
typedef GLenum (APIENTRY *PFNSTATUS)(GLenum);
static PFN1 p_active, p_client_active;
static PFN3F p_multi;

void glActiveTexture(GLenum u) { if (p_active) p_active(u); }
void glClientActiveTexture(GLenum u) { if (p_client_active) p_client_active(u); }
void glMultiTexCoord2f(GLenum u, float s, float t) { if (p_multi) p_multi(u, s, t); }

#define GET(type, name) type name = (type)wglGetProcAddress(#name)

extern unsigned g_frame;

int plat_gl_init(void) {
    static int done;
    PIXELFORMATDESCRIPTOR pfd = {sizeof pfd, 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL, PFD_TYPE_RGBA, 32};
    HWND w;
    HDC dc;
    GLuint fbo, rb[2];
    if (done) return 1;
    pfd.cDepthBits = 24;
    w = CreateWindowA("STATIC", "gltest", WS_POPUP, 0, 0, 16, 16, 0, 0, 0, 0);
    dc = GetDC(w);
    SetPixelFormat(dc, ChoosePixelFormat(dc, &pfd), &pfd);
    if (!wglMakeCurrent(dc, wglCreateContext(dc))) return 0;
    p_active = (PFN1)wglGetProcAddress("glActiveTexture");
    p_client_active = (PFN1)wglGetProcAddress("glClientActiveTexture");
    p_multi = (PFN3F)wglGetProcAddress("glMultiTexCoord2f");
    {
        GET(PFNGEN, glGenFramebuffers);
        GET(PFNBIND, glBindFramebuffer);
        GET(PFNGEN, glGenRenderbuffers);
        GET(PFNBIND, glBindRenderbuffer);
        GET(PFNSTORE, glRenderbufferStorage);
        GET(PFNATTACH, glFramebufferRenderbuffer);
        GET(PFNSTATUS, glCheckFramebufferStatus);
        if (!glGenFramebuffers) return 0;
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(0x8D40, fbo);
        glGenRenderbuffers(2, rb);
        glBindRenderbuffer(0x8D41, rb[0]);
        glRenderbufferStorage(0x8D41, 0x8058 /* RGBA8 */, PLAT_SCREEN_W, PLAT_SCREEN_H);
        glFramebufferRenderbuffer(0x8D40, 0x8CE0, 0x8D41, rb[0]);
        glBindRenderbuffer(0x8D41, rb[1]);
        glRenderbufferStorage(0x8D41, 0x81A6 /* DEPTH24 */, PLAT_SCREEN_W, PLAT_SCREEN_H);
        glFramebufferRenderbuffer(0x8D40, 0x8D00, 0x8D41, rb[1]);
        if (glCheckFramebufferStatus(0x8D40) != 0x8CD5) return 0;
    }
    plat_log("PC test graphics: %s", (const char *)glGetString(GL_RENDERER));
    done = 1;
    return 1;
}

void plat_gl_present(unsigned frame) {
    static unsigned shots[64] = {1, 2, 10, 60, 300, 1000, 3000}, n_shots = 7;
    static uint8_t pixels[PLAT_SCREEN_W * PLAT_SCREEN_H * 3];
    char path[1024];
    unsigned i;
    FILE *f;
    GLint align;
    g_frame = frame;
    if (frame % 100 == 0) {
        GlStats g = plat_take_stats();
        plat_log("per frame: %u draws asked, %u made, %u vertices", g.asked / 100, g.jobs / 100, g.verts / 100);
        plat_log_stages(100);
    }
    if (frame == 1 && getenv("SUMMONER_SHOTS")) {          /* e.g. 100,200,300 */
        char *p = getenv("SUMMONER_SHOTS");
        for (n_shots = 0; *p && n_shots < 64; p += *p == ',') shots[n_shots++] = strtoul(p, &p, 10);
    }
    if (getenv("SUMMONER_INPUT") && !getenv("SUMMONER_NOWAIT")) {     /* scripted runs play at 30 FPS */
        static uint64_t next;
        uint64_t now = plat_us();
        if (next > now) Sleep((DWORD)((next - now) / 1000));
        next = (next + 33333 > now ? next : now) + 33333;
    }
    for (i = 0; i < n_shots && shots[i] != frame; i++) {}
    if (i == n_shots) return;
    glGetIntegerv(GL_PACK_ALIGNMENT, &align);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, PLAT_SCREEN_W, PLAT_SCREEN_H, GL_RGB, GL_UNSIGNED_BYTE, pixels);
    glPixelStorei(GL_PACK_ALIGNMENT, align);
    snprintf(path, sizeof path, "%s/frame%05u.rgb", g_user_dir, frame);
    f = fopen(path, "wb");
    if (f) {
        fwrite(pixels, 1, sizeof pixels, f);
        fclose(f);
    }
}

void plat_perspective(double fovy, double aspect, double zn, double zf) {
    double t = zn * tan(fovy * 3.14159265358979323846 / 360.0);
    glFrustum(-t * aspect, t * aspect, -t, t, zn, zf);
}

void plat_look_at(double ex, double ey, double ez, double cx, double cy, double cz,
                  double ux, double uy, double uz) {
    double f[3] = {cx - ex, cy - ey, cz - ez}, s[3], u[3], m[16] = {0}, n;
    n = sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
    f[0] /= n; f[1] /= n; f[2] /= n;
    s[0] = f[1] * uz - f[2] * uy; s[1] = f[2] * ux - f[0] * uz; s[2] = f[0] * uy - f[1] * ux;
    n = sqrt(s[0] * s[0] + s[1] * s[1] + s[2] * s[2]);
    s[0] /= n; s[1] /= n; s[2] /= n;
    u[0] = s[1] * f[2] - s[2] * f[1]; u[1] = s[2] * f[0] - s[0] * f[2]; u[2] = s[0] * f[1] - s[1] * f[0];
    m[0] = s[0]; m[4] = s[1]; m[8] = s[2];
    m[1] = u[0]; m[5] = u[1]; m[9] = u[2];
    m[2] = -f[0]; m[6] = -f[1]; m[10] = -f[2];
    m[15] = 1;
    glMultMatrixd(m);
    glTranslated(-ex, -ey, -ez);
}

void plat_tex_image(unsigned id, GLint level, GLint internal, GLsizei w, GLsizei h, GLenum format, GLenum type,
                    const void *data) {
    (void)id;
    glTexImage2D(GL_TEXTURE_2D, level, internal, w, h, 0, format, type, data);
}
void plat_tex_changed(unsigned id) { (void)id; }
void plat_tex_filter(unsigned id) { (void)id; }
