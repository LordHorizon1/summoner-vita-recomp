/* The OpenGL implementation behind gl.c: vitaGL, or desktop GL for PC tests. */
#ifndef GLHOST_H
#define GLHOST_H

#define PLAT_SCREEN_W 960
#define PLAT_SCREEN_H 544

#ifdef __vita__
#include <vitaGL.h>
#else
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <GL/gl.h>
#define GL_TEXTURE0 0x84C0
#define GL_TEXTURE1 0x84C1
void glActiveTexture(GLenum unit);
void glClientActiveTexture(GLenum unit);
void glMultiTexCoord2f(GLenum unit, float s, float t);
#endif

/* drawing since the last call: draws the game asked for, draws made, vertices, time */
typedef struct { uint32_t asked, jobs, verts, us; } GlStats;
void plat_log_stages(unsigned frames);
void plat_raise_clock(void);
GlStats plat_take_stats(void);

int plat_gl_init(void);                  /* 0: run without drawing */
void plat_gl_present(unsigned frame);
void plat_perspective(double fovy, double aspect, double zn, double zf);
void plat_look_at(double ex, double ey, double ez, double cx, double cy, double cz,
                  double ux, double uy, double uz);

/* upload one level of the bound 2D texture; level > 0 are the game's own mipmaps */
void plat_tex_image(unsigned id, GLint level, GLint internal, GLsizei w, GLsizei h, GLenum format, GLenum type,
                    const void *data);
void plat_tex_changed(unsigned id);     /* after a partial update */
void plat_tex_filter(unsigned id);      /* after a filter setting */
#endif
