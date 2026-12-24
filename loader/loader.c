/* Load Sum.exe's sections into the guest arena, wire its imports to host
 * functions, and call its entry point. */
#include <setjmp.h>
#include <stdlib.h>
#include "guest.h"
#include "filecache.h"

extern const uint32_t g_func_addr[];

typedef struct { const char *dll, *name, *alias; int pop; } ArgSize;
static const ArgSize argsizes[] = {
#include "argsizes.h"
    /* OpenGL extensions, only reachable through wglGetProcAddress */
    {"ext", "", "glActiveTextureARB", 4},
    {"ext", "", "glClientActiveTextureARB", 4},
    {"ext", "", "glMultiTexCoord2fARB", 12},
    /* DirectSound methods, reached through the function tables in sound.c */
    {"ext", "", "dsb_QueryInterface", 12},
    {"ext", "", "dsb_AddRef", 4},
    {"ext", "", "dsb_Release", 4},
    {"ext", "", "dsb_GetCaps", 8},
    {"ext", "", "dsb_GetCurrentPosition", 12},
    {"ext", "", "dsb_GetFormat", 16},
    {"ext", "", "dsb_GetVolume", 8},
    {"ext", "", "dsb_GetPan", 8},
    {"ext", "", "dsb_GetFrequency", 8},
    {"ext", "", "dsb_GetStatus", 8},
    {"ext", "", "dsb_Initialize", 12},
    {"ext", "", "dsb_Lock", 32},
    {"ext", "", "dsb_Play", 16},
    {"ext", "", "dsb_SetCurrentPosition", 8},
    {"ext", "", "dsb_SetFormat", 8},
    {"ext", "", "dsb_SetVolume", 8},
    {"ext", "", "dsb_SetPan", 8},
    {"ext", "", "dsb_SetFrequency", 8},
    {"ext", "", "dsb_Stop", 4},
    {"ext", "", "dsb_Unlock", 20},
    {"ext", "", "dsb_Restore", 4},
    {"ext", "", "ds_QueryInterface", 12},
    {"ext", "", "ds_AddRef", 4},
    {"ext", "", "ds_Release", 4},
    {"ext", "", "ds_CreateSoundBuffer", 16},
    {"ext", "", "ds_GetCaps", 8},
    {"ext", "", "ds_DuplicateSoundBuffer", 12},
    {"ext", "", "ds_SetCooperativeLevel", 12},
    {"ext", "", "ds_Compact", 4},
    {"ext", "", "ds_GetSpeakerConfig", 8},
    {"ext", "", "ds_SetSpeakerConfig", 8},
    {"ext", "", "ds_Initialize", 8},
    {0, 0, 0, 0}
};

#define MAX_IMPORTS 512
static struct { const char *name; ApiFn fn; int pop; unsigned calls; } imports[MAX_IMPORTS];
static unsigned import_count;
static const char *recent[16];
static uint32_t recent_from[16];
static unsigned recent_pos;
static jmp_buf stop_jmp;
static CPU cpu;
/* the Windows stand-in the game is inside of, and how many calls there have been: read by the watch in jobs.c */
const char *volatile g_import;
volatile uint32_t g_import_calls;

/* best-effort guest call stack: stack words that point just after a call */
static void backtrace_guest(void) {
    uint32_t a, shown = 0;
    plat_log("guest call chain, innermost first:");
    for (a = cpu.r[ESP]; a + 4 <= G_STACK_TOP && shown < 24; a += 4) {
        uint32_t v = rd32(a);
        if (v < 0x401006u || v >= 0x57e000u) continue;
        if (rd8(v - 5) == 0xE8 || (rd8(v - 6) == 0xFF && rd8(v - 5) == 0x15) || rd8(v - 2) == 0xFF) {
            plat_log("    returns to %08x", v);
            shown++;
        }
    }
}

/* the same on one line, from another thread while the game hangs: the stack pointer is the one of the last call */
void guest_where(char *line, int room) {
    uint32_t a = cpu.r[ESP], shown = 0;
    int n = snprintf(line, (size_t)room, "stack %08x, eax %x ecx %x edx %x ebx %x esi %x edi %x; returns to", a, cpu.r[EAX], cpu.r[ECX],
                     cpu.r[EDX], cpu.r[EBX], cpu.r[ESI], cpu.r[EDI]);
    if (a < G_STACK_LOW + 256 || a >= G_STACK_TOP) return;
    for (a = (a & ~3u) - 256; a + 4 <= G_STACK_TOP && shown < 40 && n < room - 12; a += 4) {
        uint32_t v = rd32(a);
        if (v < 0x401006u || v >= 0x57e000u) continue;
        if (rd8(v - 5) == 0xE8 || (rd8(v - 6) == 0xFF && rd8(v - 5) == 0x15) || rd8(v - 2) == 0xFF) {
            n += snprintf(line + n, (size_t)(room - n), "%s%x", a < cpu.r[ESP] ? " -" : " ", v);
            shown++;
        }
    }
}
void guest_recent(char *line, int room) {
    unsigned i;
    int n = 0;
    line[0] = 0;
    for (i = 1; i <= 8 && i <= recent_pos && n < room - 60; i++)
        n += snprintf(line + n, (size_t)(room - n), " %.30s(%x)", recent[(recent_pos - i) & 15], recent_from[(recent_pos - i) & 15]);
}

void guest_stop(const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    plat_log("STOP: %s", msg);
    longjmp(stop_jmp, 1);
}

void guest_quit(void) {
    plat_log("the player quit the game");
    longjmp(stop_jmp, 1);
}

void host_fatal(CPU *c, uint32_t va, const char *what) {
    guest_stop("%s at guest %08x (esp %08x, stack top %08x %08x %08x)", what, va, c->r[ESP],
               rd32(c->r[ESP]), rd32(c->r[ESP] + 4), rd32(c->r[ESP] + 8));
}

static ApiFn find_api(const char *name) {
    const Api *tables[4];
    int t, i;
    tables[0] = g_api_kernel;
    tables[1] = g_api_user;
    tables[2] = g_api_gl;
    tables[3] = g_api_sound;
    for (t = 0; t < 4; t++)
        for (i = 0; tables[t][i].name; i++)
            if (!strcmp(tables[t][i].name, name)) return tables[t][i].fn;
    return 0;
}

static uint32_t add_import(const char *name, int pop) {
    if (import_count >= MAX_IMPORTS) guest_stop("too many imports");
    imports[import_count].name = name;
    imports[import_count].fn = find_api(name);
    imports[import_count].pop = pop;
    return IMPORT_BASE + 4 * import_count++;
}

/* GetProcAddress: hand out a token for a function the game looks up by name */
uint32_t import_token(const char *name) {
    unsigned i;
    int k;
    for (i = 0; i < import_count; i++)
        if (!strcmp(imports[i].name, name)) return IMPORT_BASE + 4 * i;
    for (k = 0; argsizes[k].dll; k++)
        if (!strcmp(argsizes[k].alias, name)) return add_import(argsizes[k].alias, argsizes[k].pop);
    return 0;
}

void host_import(CPU *c, unsigned index) {
    uint32_t esp = c->r[ESP];
    if (index >= import_count) guest_stop("call through bad import token %u", index);
    recent_from[recent_pos & 15] = rd32(esp);
    recent[recent_pos++ & 15] = imports[index].name;
    imports[index].calls++;
    if (!imports[index].fn)
        guest_stop("Windows function not implemented yet: %s (caller %08x)", imports[index].name, rd32(esp));
    {
        const char *was = g_import;
        g_import = imports[index].name;
        g_import_calls++;
        c->r[EAX] = imports[index].fn(c);
        g_import = was;
        g_import_calls++;
    }
    c->r[ESP] = esp + 4 + imports[index].pop;
}

uint32_t guest_string(const char *s) {
    static uint32_t next = G_STRINGS;
    uint32_t at = next, n = (uint32_t)strlen(s) + 1;
    if (at + n > G_STACK_LOW) guest_stop("string area full");
    memcpy(HOST(at), s, n);
    next += (n + 7u) & ~7u;
    return at;
}

static uint32_t le32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t le16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }

static uint32_t load_image(void) {
    char path[512];
    uint8_t hdr[0x1000];
    FILE *f;
    uint32_t pe, opt, base, nsec, i, entry, dir;
    snprintf(path, sizeof path, "%s/Sum.exe", g_game_dir);
    f = fopen(path, "rb");
    if (!f) guest_stop("cannot open %s: copy your game files there", path);
    if (fread(hdr, 1, sizeof hdr, f) != sizeof hdr) guest_stop("Sum.exe is too short");
    pe = le32(hdr + 0x3c);
    opt = pe + 24;
    nsec = le16(hdr + pe + 6);
    base = le32(hdr + opt + 28);
    entry = base + le32(hdr + opt + 16);
    if (base != G_IMAGE) guest_stop("unexpected image base %08x", base);
    memcpy(HOST(G_IMAGE), hdr, sizeof hdr);
    for (i = 0; i < nsec; i++) {
        const uint8_t *s = hdr + opt + le16(hdr + pe + 20) + i * 40;
        uint32_t vsize = le32(s + 8), va = le32(s + 12), rsize = le32(s + 16), off = le32(s + 20);
        uint32_t n = rsize < vsize ? rsize : vsize;
        fseek(f, (long)off, SEEK_SET);
        if (fread(HOST(base + va), 1, n, f) != n) guest_stop("Sum.exe read error");
    }
    fclose(f);

    for (dir = base + le32(hdr + opt + 104); rd32(dir + 12); dir += 20) {
        const char *dll = GSTR(base + rd32(dir + 12));
        uint32_t oft = rd32(dir), ft = rd32(dir + 16), k;
        uint32_t src = base + (oft ? oft : ft);
        for (k = 0; rd32(src + 4 * k); k++) {
            uint32_t v = rd32(src + 4 * k);
            char name[128], lower[64];
            int j;
            if (v >> 31) snprintf(name, sizeof name, "ord%u", v & 0xffff);
            else snprintf(name, sizeof name, "%s", GSTR(base + v + 2));
            for (j = 0; dll[j] && j < 63; j++) lower[j] = (char)(dll[j] | (dll[j] >= 'A' && dll[j] <= 'Z' ? 32 : 0));
            lower[j] = 0;
            for (j = 0; argsizes[j].dll; j++)
                if (!strcmp(argsizes[j].dll, lower) && !strcmp(argsizes[j].name, name)) break;
            if (!argsizes[j].dll) guest_stop("unknown import %s!%s (a different Sum.exe version?)", lower, name);
            wr32(base + ft + 4 * k, add_import(argsizes[j].alias, argsizes[j].pop));
        }
    }
    return entry;
}

void loader_report(void) {
    unsigned i;
    plat_log("last Windows calls, oldest first:");
    for (i = 0; i < 16; i++)
        if (recent[(recent_pos + i) & 15])
            plat_log("    %s from %08x", recent[(recent_pos + i) & 15], recent_from[(recent_pos + i) & 15]);
    backtrace_guest();
    plat_log("most used:");
    for (i = 0; i < import_count; i++)
        if (imports[i].calls > 200) plat_log("    %s x%u", imports[i].name, imports[i].calls);
    plat_log("peak guest heap: %u KB", gheap_peak() / 1024);
}

int loader_run(void *arena) {
    unsigned i, implemented = 0;
    uint32_t entry;
    g_delta = (uintptr_t)arena - G_IMAGE;
    if (setjmp(stop_jmp)) {
        loader_report();
        return 1;
    }
    entry = load_image();
    for (i = 0; i < import_count; i++) implemented += imports[i].fn != 0;
    plat_log("loaded: %u imports, %u have stand-ins", import_count, implemented);
    gheap_init();
    cache_start();
    wr32(G_TEB + 0x00, 0xffffffffu);        /* end of exception handler chain */
    wr32(G_TEB + 0x04, G_STACK_TOP);
    wr32(G_TEB + 0x08, G_STACK_LOW);
    wr32(G_TEB + 0x18, G_TEB);
    cpu.fs_base = G_TEB;
    cpu.fcw = 0x27f;
    cpu.r[ESP] = G_STACK_TOP - 64;
    push32(&cpu, 0);
    plat_log("entering game code at %08x", entry);
    dispatch(&cpu, entry);
    plat_log("game code returned");
    return 0;
}
