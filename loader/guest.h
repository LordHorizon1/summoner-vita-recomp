/* Shared between the loader, the Windows stand-ins and the platform layer. */
#ifndef GUEST_H
#define GUEST_H

#include <stdarg.h>
#include <stdio.h>
#include "cpu.h"

/* guest address space, one contiguous host block */
#define G_IMAGE      0x00400000u
#define G_TEB        0x03000000u
#define G_STRINGS    0x03010000u
#define G_STACK_LOW  0x03100000u
#define G_STACK_TOP  0x03200000u
#define G_HEAP       0x03200000u
#define G_HEAP_END   0x07A00000u
#define G_VIRTUAL    0x07A00000u
#define G_END        0x08A00000u
#define ARENA_SIZE   (G_END - G_IMAGE)

#define IMPORT_BASE  0xF0000000u

#define ARG(i)       rd32(c->r[ESP] + 4u + 4u * (i))
#define ARGF(i)      rdf32(c->r[ESP] + 4u + 4u * (i))
#define GSTR(a)      ((char *)HOST(a))

typedef uint32_t (*ApiFn)(CPU *c);
typedef struct { const char *name; ApiFn fn; } Api;
extern const Api g_api_kernel[], g_api_user[], g_api_gl[], g_api_sound[];

/* platform layer */
void plat_log(const char *fmt, ...);
uint64_t plat_us(void);
void plat_sleep_ms(uint32_t ms);
void plat_mkdir(const char *path);
/* calls cb for every entry of a host directory; returns 0 if it does not exist */
int plat_listdir(const char *path, void (*cb)(const char *name, int is_dir, uint32_t size, void *ctx), void *ctx);
extern const char *g_game_dir;      /* read-only game files */
extern const char *g_user_dir;      /* everything the game writes */

/* file access costs since the last call, for finding slow loading */
void io_report(const char *when);

/* loader */
int loader_run(void *arena);
void loader_report(void);
void guest_stop(const char *fmt, ...);
void guest_quit(void);        /* the player chose to leave the game */
uint32_t guest_string(const char *s);
uint32_t import_token(const char *name);

/* guest heap */
void gheap_init(void);
uint32_t gheap_alloc(uint32_t size, int zero);
void gheap_free(uint32_t p);
uint32_t gheap_size(uint32_t p);
uint32_t gheap_realloc(uint32_t p, uint32_t size, int zero, int in_place_only);
uint32_t gheap_peak(void);

#endif
