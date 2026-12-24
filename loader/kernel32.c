/* kernel32 and advapi32 stand-ins. Each reads its stdcall arguments with ARG(n). */
#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <time.h>
#include "filecache.h"
#include "guest.h"
#include <sys/stat.h>
#ifdef __vita__
#include <psp2/rtc.h>
#endif

#define API(name) static uint32_t api_##name(CPU *c)
#define RET(name, value) API(name) { (void)c; return (value); }
#define INVALID_HANDLE 0xffffffffu

static uint32_t last_error;

/* ---- paths ------------------------------------------------------------ */
static char cwd[260];       /* relative to the game root, '/' separated */

/* Windows path -> path relative to the game root */
static void rel_path(const char *in, char *out, size_t cap) {
    char tmp[520];
    size_t n = 0;
    const char *p = in;
    if (p[0] && p[1] == ':') {
        p += 2;
        while (*p == '\\' || *p == '/') p++;
        if (!strncmp(p, "Summoner", 8) && (!p[8] || p[8] == '\\' || p[8] == '/')) p += 8;
    } else if (*p != '\\' && *p != '/' && cwd[0]) {
        n = (size_t)snprintf(tmp, sizeof tmp, "%s/", cwd);
    }
    while (*p == '\\' || *p == '/') p++;
    for (; *p && n < sizeof tmp - 1; p++) tmp[n++] = *p == '\\' ? '/' : *p;
    while (n && tmp[n - 1] == '/') n--;
    tmp[n] = 0;
    while (!strncmp(tmp, "./", 2)) memmove(tmp, tmp + 2, strlen(tmp + 2) + 1);
    if (!strcmp(tmp, ".")) tmp[0] = 0;
    snprintf(out, cap, "%s", tmp);
}

/* ---- file access costs ------------------------------------------------- */
typedef struct { unsigned n; uint64_t us; } Cost;
static Cost cost_dir, cost_open, cost_read, cost_seek;
static unsigned skipped;                /* lookups answered by the missing list */
static uint64_t read_bytes;
#define TIMED(cost, stmt) do { uint64_t t0_ = plat_us(); stmt; (cost).us += plat_us() - t0_; (cost).n++; } while (0)

void io_report(const char *when) {
    static uint64_t last;
    uint64_t now = plat_us(), io = cost_dir.us + cost_open.us + cost_read.us + cost_seek.us;
    plat_log("loading, %s: %u ms, of which files %u ms: folder searches %u (%u ms), opens %u (%u ms), "
             "reads %u (%u ms, %u KB), seeks %u (%u ms); %u lookups skipped as known missing",
             when, (unsigned)((now - last) / 1000), (unsigned)(io / 1000),
             cost_dir.n, (unsigned)(cost_dir.us / 1000), cost_open.n, (unsigned)(cost_open.us / 1000),
             cost_read.n, (unsigned)(cost_read.us / 1000), (unsigned)(read_bytes / 1024),
             cost_seek.n, (unsigned)(cost_seek.us / 1000), skipped);
    memset(&cost_dir, 0, sizeof cost_dir);
    memset(&cost_open, 0, sizeof cost_open);
    memset(&cost_read, 0, sizeof cost_read);
    memset(&cost_seek, 0, sizeof cost_seek);
    skipped = 0;
    read_bytes = 0;
    last = now;
}

/* ---- known-missing paths ------------------------------------------------
 * The game looks for loose files in a dozen folders before using a packfile,
 * tens of thousands of times while loading. Asking the memory card each time
 * is slow, so remember what is not there. Only the game changes files here, so
 * everything remembered is dropped when it creates, writes, moves or deletes. */
#define MISSING_SLOTS 4096u
static char *missing[MISSING_SLOTS];
static unsigned missing_count;

/* the same idea for folders that do exist: keep their file lists */
typedef struct { char name[260]; int is_dir; uint32_t size; } Entry;
typedef struct { char *path; Entry *e; int n, cap; } Listing;
#define MAX_LISTINGS 8
static Listing listings[MAX_LISTINGS];
static int listing_count;

static char **missing_slot(const char *path) {
    uint32_t h = 2166136261u;
    const char *p;
    for (p = path; *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
    for (h %= MISSING_SLOTS; missing[h] && strcmp(missing[h], path); h = (h + 1) % MISSING_SLOTS) {}
    return &missing[h];
}
static int known_missing(const char *path) {
    if (!*missing_slot(path)) return 0;
    skipped++;
    return 1;
}
static void forget_missing(void) {
    unsigned i;
    while (listing_count) {
        Listing *l = &listings[--listing_count];
        free(l->path);
        free(l->e);
        memset(l, 0, sizeof *l);
    }
    if (!missing_count) return;
    for (i = 0; i < MISSING_SLOTS; i++) { free(missing[i]); missing[i] = 0; }
    missing_count = 0;
}
static void note_missing(const char *path) {
    char **slot, *copy;
    if (missing_count >= MISSING_SLOTS / 2) forget_missing();
    slot = missing_slot(path);
    if (*slot || !(copy = malloc(strlen(path) + 1))) return;
    strcpy(copy, path);
    *slot = copy;
    missing_count++;
}

/* Packfiles stay open: the game opens, reads once and closes them hundreds of
 * times while loading. They are never written. */
#define MAX_KEPT 12
static struct { FILE *f; int busy; char path[300]; } kept[MAX_KEPT];

static FILE *open_existing(const char *path) {
    size_t len = strlen(path);
    FILE *f;
    int i, free_slot = -1;
    if (known_missing(path)) return 0;
    for (i = 0; i < MAX_KEPT; i++) {
        if (!kept[i].f) { free_slot = i; continue; }
        if (kept[i].busy || strcmp(kept[i].path, path)) continue;
        kept[i].busy = 1;
        rewind(kept[i].f);
        return kept[i].f;
    }
    TIMED(cost_open, f = fopen(path, "rb"));
    if (!f) {
        if (errno == ENOENT) note_missing(path);
        return 0;
    }
    /* no buffer: one game read is then one card read, straight into game memory */
    setvbuf(f, 0, _IONBF, 0);
    if (free_slot >= 0 && len > 4 && len < sizeof kept[0].path && !strcmp(path + len - 4, ".vpp")) {
        kept[free_slot].f = f;
        kept[free_slot].busy = 1;
        strcpy(kept[free_slot].path, path);
    }
    return f;
}
static void close_game_file(FILE *f) {
    int i;
    for (i = 0; i < MAX_KEPT; i++)
        if (kept[i].f == f) { kept[i].busy = 0; return; }
    fclose(f);
}
/* the name of an open pack file, 0 for any other file */
static const char *kept_path(FILE *f) {
    int i;
    for (i = 0; i < MAX_KEPT; i++) if (kept[i].f == f) return kept[i].path;
    return 0;
}
/* before anything on disk may be replaced */
static void drop_kept(void) {
    int i;
    for (i = 0; i < MAX_KEPT; i++)
        if (kept[i].f && !kept[i].busy) { fclose(kept[i].f); kept[i].f = 0; }
}
static void keep_entry(const char *name, int is_dir, uint32_t size, void *ctx) {
    Listing *l = ctx;
    if (l->n == l->cap) {
        int cap = l->cap ? l->cap * 2 : 32;
        Entry *e = realloc(l->e, cap * sizeof *e);
        if (!e) return;
        l->e = e;
        l->cap = cap;
    }
    snprintf(l->e[l->n].name, sizeof l->e[0].name, "%s", name);
    l->e[l->n].is_dir = is_dir;
    l->e[l->n++].size = size;
}
static void list_existing(const char *path, void (*cb)(const char *, int, uint32_t, void *), void *ctx) {
    Listing *l = 0;
    int i, exists;
    if (known_missing(path)) return;
    for (i = 0; i < listing_count; i++)
        if (!strcmp(listings[i].path, path)) { l = &listings[i]; skipped++; }
    if (!l) {
        if (listing_count == MAX_LISTINGS) forget_missing();
        l = &listings[listing_count];
        TIMED(cost_dir, exists = plat_listdir(path, keep_entry, l));
        if (!exists) { note_missing(path); return; }
        l->path = malloc(strlen(path) + 1);
        strcpy(l->path, path);
        listing_count++;
    }
    for (i = 0; i < l->n; i++) cb(l->e[i].name, l->e[i].is_dir, l->e[i].size, ctx);
}

static FILE *open_game_file(const char *name, const char *mode, int writing) {
    char rel[520], path[1024], game[1024];
    FILE *f;
    rel_path(name, rel, sizeof rel);
    snprintf(path, sizeof path, "%s/%s", g_user_dir, rel);
    if (writing) {
        size_t len = strlen(rel);
        forget_missing();
        if (len > 4 && !strcmp(rel + len - 4, ".vpp")) drop_kept();
    }
    f = writing ? fopen(path, mode) : open_existing(path);
    if (f) return f;
    snprintf(game, sizeof game, "%s/%s", g_game_dir, rel);
    if (!writing) return open_existing(game);
    /* first write to a shipped file: copy it into the user folder, never touch the original */
    {
        FILE *src = fopen(game, "rb"), *dst;
        char *slash;
        snprintf(game, sizeof game, "%s", path);
        for (slash = game + strlen(g_user_dir) + 1; (slash = strchr(slash, '/')) != 0; slash++) {
            *slash = 0;
            plat_mkdir(game);
            *slash = '/';
        }
        if (src) {
            dst = fopen(path, "wb");
            if (dst) {
                char buf[4096];
                size_t got;
                while ((got = fread(buf, 1, sizeof buf, src)) > 0) fwrite(buf, 1, got, dst);
                fclose(dst);
            }
            fclose(src);
        }
    }
    return fopen(path, mode);
}

/* for the sound files (sound.c) */
FILE *game_file_open(const char *name) { return open_game_file(name, "rb", 0); }
void game_file_close(FILE *f) { close_game_file(f); }

/* ---- handles ---------------------------------------------------------- */
#define MAX_FILES 64
#define FILE_HANDLE 0x1000u
static FILE *files[MAX_FILES];
static uint8_t written[MAX_FILES];      /* sizes in the kept folder lists may change */

static FILE *file_of(uint32_t h) {
    uint32_t i = h - FILE_HANDLE;
    return i < MAX_FILES ? files[i] : 0;
}

API(CreateFileA) {
    const char *name = GSTR(ARG(0));
    uint32_t access = ARG(1), disp = ARG(4);
    int writing = (access & 0x40000000u) != 0, i;
    FILE *f = 0;
    for (i = 0; i < MAX_FILES && files[i]; i++) {}
    if (i == MAX_FILES) return INVALID_HANDLE;
    if (disp == 1 || disp == 2 || disp == 4) {       /* may create */
        if (disp != 2) f = open_game_file(name, writing ? "r+b" : "rb", writing);
        if (f && disp == 1) { close_game_file(f); last_error = 80; return INVALID_HANDLE; }
        if (!f) f = open_game_file(name, "w+b", 1);
    } else {
        f = open_game_file(name, disp == 5 ? "w+b" : writing ? "r+b" : "rb", writing);
    }
    if (!f) {
        plat_log("file not found: %s", name);
        last_error = 2;
        return INVALID_HANDLE;
    }
    files[i] = f;
    written[i] = (uint8_t)writing;
    last_error = 0;
    return FILE_HANDLE + i;
}

extern unsigned g_frame;
API(ReadFile) {
    FILE *f = file_of(ARG(0));
    uint32_t got = 0;
    if (f) {
        const char *path = kept_path(f);
        uint32_t at = path ? (uint32_t)ftell(f) : 0;
        if (path && cache_get(path, at, HOST(ARG(1)), ARG(2))) {
            got = ARG(2);
            fseek(f, (long)(at + got), SEEK_SET);
        } else {
            TIMED(cost_read, got = (uint32_t)fread(HOST(ARG(1)), 1, ARG(2), f));
            if (path && got == ARG(2)) cache_put(path, at, HOST(ARG(1)), got);
        }
    }
    read_bytes += got;
    if (getenv("SUMMONER_READS") && f) printf("READ %u %p %ld %u %u\n", g_frame, (void *)f, ftell(f) - (long)got, got, cost_read.n);
    if (ARG(3)) wr32(ARG(3), got);
    return f != 0;
}
API(WriteFile) {
    FILE *f = file_of(ARG(0));
    uint32_t n = ARG(2);
    if (ARG(0) < 4) plat_log("game output: %.*s", (int)n, GSTR(ARG(1)));
    else if (f) forget_missing(), n = (uint32_t)fwrite(HOST(ARG(1)), 1, n, f);
    else n = 0;
    if (ARG(3)) wr32(ARG(3), n);
    return 1;
}
API(SetFilePointer) {
    FILE *f = file_of(ARG(0));
    static const int whence[3] = {SEEK_SET, SEEK_CUR, SEEK_END};
    int bad;
    if (!f || ARG(3) > 2) return 0xffffffffu;
    TIMED(cost_seek, bad = fseek(f, (long)(int32_t)ARG(1), whence[ARG(3)]));
    if (bad) return 0xffffffffu;
    if (ARG(2)) wr32(ARG(2), 0);
    return (uint32_t)ftell(f);
}
API(GetFileSize) {
    FILE *f = file_of(ARG(0));
    long at, end;
    if (!f) return 0xffffffffu;
    at = ftell(f);
    fseek(f, 0, SEEK_END);
    end = ftell(f);
    fseek(f, at, SEEK_SET);
    if (ARG(1)) wr32(ARG(1), 0);
    return (uint32_t)end;
}
API(CloseHandle) {
    uint32_t i = ARG(0) - FILE_HANDLE;
    if (i < MAX_FILES && files[i]) {
        close_game_file(files[i]);
        files[i] = 0;
        if (written[i]) forget_missing();
    }
    return 1;
}
API(FlushFileBuffers) { FILE *f = file_of(ARG(0)); if (f) fflush(f), forget_missing(); return 1; }
RET(SetEndOfFile, 1)
API(GetFileType) { return ARG(0) < 4 ? 2 : file_of(ARG(0)) ? 1 : 0; }
API(GetStdHandle) { return ARG(0) == (uint32_t)-10 ? 1 : ARG(0) == (uint32_t)-11 ? 2 : 3; }
RET(SetStdHandle, 1)
API(SetHandleCount) { return ARG(0); }

/* ---- directories ------------------------------------------------------ */
typedef struct { Entry *e; int n, cap, at; char pattern[260], dir[260]; } Find;
#define MAX_FINDS 16
#define FIND_HANDLE 0x2000u
static Find finds[MAX_FINDS];

static int wild(const char *p, const char *s) {
    if (!*p) return !*s;
    if (*p == '*') return wild(p + 1, s) || (*s && wild(p, s + 1));
    if (*s && (*p == '?' || tolower((unsigned char)*p) == tolower((unsigned char)*s))) return wild(p + 1, s + 1);
    return 0;
}

static void collect(const char *name, int is_dir, uint32_t size, void *ctx) {
    Find *f = ctx;
    int i;
    if (!wild(f->pattern, name)) return;
    for (i = 0; i < f->n; i++)
        if (!strcmp(f->e[i].name, name)) return;        /* user folder wins */
    if (f->n == f->cap) {
        f->cap = f->cap ? f->cap * 2 : 64;
        f->e = realloc(f->e, f->cap * sizeof *f->e);
    }
    snprintf(f->e[f->n].name, sizeof f->e[0].name, "%s", name);
    f->e[f->n].is_dir = is_dir;
    f->e[f->n++].size = size;
}

static int64_t local_offset(void);
static void fill_find(uint32_t out, const Find *f, const Entry *e) {
    size_t len = strlen(e->name);
    memset(HOST(out), 0, 320);
    if (len > 4 && !strcmp(e->name + len - 4, ".sav")) {        /* the list of saved games shows when */
        char path[1024];
        struct stat st;
        int there;
        snprintf(path, sizeof path, "%s/%s/%s", g_user_dir, f->dir, e->name);
        there = !stat(path, &st);
        snprintf(path, sizeof path, "%s/%s/%s", g_game_dir, f->dir, e->name);
        if (there || !stat(path, &st)) {
            uint64_t t = (uint64_t)((int64_t)st.st_mtime + local_offset() + 11644473600ll) * 10000000ull;
            int i;
            for (i = 4; i <= 20; i += 8) memcpy(HOST(out + (uint32_t)i), &t, 8);
        }
    }
    wr32(out, e->is_dir ? 0x10 : 0x80);
    wr32(out + 32, e->size);
    memcpy(HOST(out + 44), e->name, strlen(e->name) + 1);
}

API(FindFirstFileA) {
    char rel[520], path[1024], *slash;
    const char *pat, *dir;
    Find *f;
    int i;
    for (i = 0; i < MAX_FINDS && finds[i].e; i++) {}
    if (i == MAX_FINDS) return INVALID_HANDLE;
    f = &finds[i];
    rel_path(GSTR(ARG(0)), rel, sizeof rel);
    slash = strrchr(rel, '/');
    if (slash) { *slash = 0; dir = rel; pat = slash + 1; }
    else { dir = ""; pat = rel; }
    if (!strcmp(pat, "*.*")) pat = "*";
    snprintf(f->pattern, sizeof f->pattern, "%s", pat);
    snprintf(f->dir, sizeof f->dir, "%s", dir);
    f->n = f->at = f->cap = 0;
    snprintf(path, sizeof path, "%s/%s", g_user_dir, dir);
    list_existing(path, collect, f);
    snprintf(path, sizeof path, "%s/%s", g_game_dir, dir);
    list_existing(path, collect, f);
    if (!f->n) { last_error = 2; return INVALID_HANDLE; }
    fill_find(ARG(1), f, &f->e[0]);
    f->at = 1;
    return FIND_HANDLE + i;
}
API(FindNextFileA) {
    uint32_t i = ARG(0) - FIND_HANDLE;
    if (i >= MAX_FINDS || !finds[i].e || finds[i].at >= finds[i].n) { last_error = 18; return 0; }
    fill_find(ARG(1), &finds[i], &finds[i].e[finds[i].at]);
    finds[i].at++;
    return 1;
}
API(FindClose) {
    uint32_t i = ARG(0) - FIND_HANDLE;
    if (i < MAX_FINDS) { free(finds[i].e); finds[i].e = 0; }
    return 1;
}
API(GetFileAttributesA) {
    char rel[520];
    FILE *f;
    rel_path(GSTR(ARG(0)), rel, sizeof rel);
    f = open_game_file(GSTR(ARG(0)), "rb", 0);
    if (f) { close_game_file(f); return 0x80; }
    if (!rel[0]) return 0x10;
    last_error = 2;
    return 0xffffffffu;
}
RET(SetFileAttributesA, 1)
API(GetCurrentDirectoryA) {
    char full[300], *p;
    snprintf(full, sizeof full, "C:\\Summoner%s%s", cwd[0] ? "\\" : "", cwd);
    for (p = full; *p; p++)
        if (*p == '/') *p = '\\';
    if (ARG(0) > strlen(full)) strcpy(GSTR(ARG(1)), full);
    return (uint32_t)strlen(full);
}
API(SetCurrentDirectoryA) { rel_path(GSTR(ARG(0)), cwd, sizeof cwd); return 1; }
API(GetFullPathNameA) {
    char rel[520], full[560], *p, *slash;
    rel_path(GSTR(ARG(0)), rel, sizeof rel);
    snprintf(full, sizeof full, "C:\\Summoner\\%s", rel);
    for (p = full; *p; p++)
        if (*p == '/') *p = '\\';
    if (ARG(1) > strlen(full)) {
        strcpy(GSTR(ARG(2)), full);
        slash = strrchr(full, '\\');
        if (ARG(3)) wr32(ARG(3), ARG(2) + (uint32_t)(slash + 1 - full));
    }
    return (uint32_t)strlen(full);
}
API(CreateDirectoryA) {
    char rel[520], path[1024];
    rel_path(GSTR(ARG(0)), rel, sizeof rel);
    snprintf(path, sizeof path, "%s/%s", g_user_dir, rel);
    forget_missing();
    plat_mkdir(path);
    return 1;
}
API(DeleteFileA) {
    char rel[520], path[1024];
    rel_path(GSTR(ARG(0)), rel, sizeof rel);
    snprintf(path, sizeof path, "%s/%s", g_user_dir, rel);
    forget_missing();
    drop_kept();
    return remove(path) == 0;
}
API(MoveFileA) {
    char a[520], b[520], pa[1024], pb[1024];
    rel_path(GSTR(ARG(0)), a, sizeof a);
    rel_path(GSTR(ARG(1)), b, sizeof b);
    snprintf(pa, sizeof pa, "%s/%s", g_user_dir, a);
    snprintf(pb, sizeof pb, "%s/%s", g_user_dir, b);
    forget_missing();
    drop_kept();
    return rename(pa, pb) == 0;
}
RET(GetDriveTypeA, 3)
API(GetVolumeInformationA) {
    if (ARG(1) && ARG(2)) wr8(ARG(1), 0);
    if (ARG(3)) wr32(ARG(3), 0x12345678);
    if (ARG(4)) wr32(ARG(4), 255);
    if (ARG(5)) wr32(ARG(5), 0);
    if (ARG(6) && ARG(7) > 4) strcpy(GSTR(ARG(6)), "NTFS");
    return 1;
}

/* ---- memory ----------------------------------------------------------- */
RET(HeapCreate, 0x3000)
RET(HeapDestroy, 1)
API(HeapAlloc) {
    uint32_t p = gheap_alloc(ARG(2), (ARG(1) & 8) != 0);
    if (!p) plat_log("[RAM-bound] guest heap exhausted: %u bytes requested", ARG(2));
    return p;
}
API(HeapFree) { gheap_free(ARG(2)); return 1; }
API(HeapSize) { return gheap_size(ARG(2)); }
API(HeapReAlloc) { return gheap_realloc(ARG(2), ARG(3), (ARG(1) & 8) != 0, (ARG(1) & 0x10) != 0); }

/* VirtualAlloc: 64 KB granules in their own region */
#define GRANULES ((G_END - G_VIRTUAL) >> 16)
static uint16_t vrun[GRANULES];          /* run length at the first granule */
static uint8_t vused[GRANULES];

API(VirtualAlloc) {
    uint32_t addr = ARG(0), size = ARG(1), n, i, j;
    if (addr) {                          /* commit inside an existing reservation */
        if (addr >= G_VIRTUAL && addr + size <= G_END && vused[(addr - G_VIRTUAL) >> 16]) return addr & ~0xfffu;
        last_error = 487;
        return 0;
    }
    n = (size + 0xffffu) >> 16;
    for (i = 0; i + n <= GRANULES; i++) {
        for (j = 0; j < n && !vused[i + j]; j++) {}
        if (j == n) {
            memset(vused + i, 1, n);
            vrun[i] = (uint16_t)n;
            memset(HOST(G_VIRTUAL + (i << 16)), 0, n << 16);
            return G_VIRTUAL + (i << 16);
        }
        i += j;
    }
    plat_log("[RAM-bound] guest VirtualAlloc region exhausted: %u bytes requested", size);
    last_error = 8;
    return 0;
}
API(VirtualFree) {
    uint32_t i = (ARG(0) - G_VIRTUAL) >> 16;
    if ((ARG(2) & 0x8000) && i < GRANULES && vrun[i]) {
        memset(vused + i, 0, vrun[i]);
        vrun[i] = 0;
    }
    return 1;
}
API(VirtualQuery) {
    uint32_t a = ARG(0) & ~0xfffu, out = ARG(1);
    wr32(out, a); wr32(out + 4, a); wr32(out + 8, 4); wr32(out + 12, 0x1000);
    wr32(out + 16, 0x1000); wr32(out + 20, 4); wr32(out + 24, 0x20000);
    return 28;
}
static int readable(uint32_t a, uint32_t n) { return a >= G_IMAGE && a < G_END && n <= G_END - a; }
API(IsBadReadPtr) { return ARG(1) && !readable(ARG(0), ARG(1)); }
API(IsBadWritePtr) { return ARG(1) && !readable(ARG(0), ARG(1)); }
API(IsBadCodePtr) { return !readable(ARG(0), 1); }
API(GlobalMemoryStatus) {
    uint32_t o = ARG(0);
    wr32(o, 32); wr32(o + 4, 50);
    wr32(o + 8, 256u << 20); wr32(o + 12, 128u << 20);
    wr32(o + 16, 512u << 20); wr32(o + 20, 256u << 20);
    wr32(o + 24, 0x7fff0000u); wr32(o + 28, 0x40000000u);
    return 0;
}
API(GlobalLock) { return ARG(0); }
RET(GlobalUnlock, 1)

/* ---- process, modules, threads ---------------------------------------- */
RET(GetVersion, 0x0A280105u)
API(GetVersionExA) {
    uint32_t o = ARG(0);
    wr32(o + 4, 5); wr32(o + 8, 1); wr32(o + 12, 2600); wr32(o + 16, 2); wr8(o + 20, 0);
    return 1;
}
API(GetCommandLineA) {
    static uint32_t s;
    (void)c;
    if (!s) s = guest_string("C:\\Summoner\\Sum.exe");
    return s;
}
API(GetStartupInfoA) { memset(HOST(ARG(0)), 0, 68); wr32(ARG(0), 68); return 0; }
API(GetModuleFileNameA) {
    static const char *name = "C:\\Summoner\\Sum.exe";
    if (ARG(2) <= strlen(name)) return 0;
    strcpy(GSTR(ARG(1)), name);
    return (uint32_t)strlen(name);
}
API(GetModuleHandleA) { return ARG(0) ? 0x10000000u : G_IMAGE; }
/* only the libraries the port stands in for; glide2x stays absent on purpose */
API(LoadLibraryA) {
    const char *n = GSTR(ARG(0));
    plat_log("LoadLibrary %s", n);
    return strstr(n, "glide") || strstr(n, "GLIDE") ? 0 : 0x10000000u;
}
RET(FreeLibrary, 1)
API(GetProcAddress) {
    uint32_t t = ARG(1) > 0xffff ? import_token(GSTR(ARG(1))) : 0;
    if (!t && ARG(1) > 0xffff) plat_log("GetProcAddress: %s not available", GSTR(ARG(1)));
    return t;
}
static uint32_t environment(void) {
    static uint32_t s;
    if (!s) { s = guest_string("A=1"); wr32(s + 4, 0); }
    return s;
}
API(GetEnvironmentStrings) { (void)c; return environment(); }
API(GetEnvironmentStringsW) {
    static uint32_t s;
    (void)c;
    if (!s) { s = guest_string("......."); wr32(s, 0x003d0041); wr32(s + 4, 0x00000031); }
    return s;
}
RET(FreeEnvironmentStringsA, 1)
RET(FreeEnvironmentStringsW, 1)
RET(GetEnvironmentVariableA, 0)
RET(SetEnvironmentVariableA, 1)
API(GetSystemInfo) {
    uint32_t o = ARG(0);
    memset(HOST(o), 0, 36);
    wr32(o + 4, 4096); wr32(o + 8, 0x10000); wr32(o + 12, 0x7ffeffff);
    wr32(o + 16, 1); wr32(o + 20, 1); wr32(o + 24, 586); wr32(o + 28, 0x10000);
    return 0;
}
RET(GetCurrentProcess, 0xffffffffu)
RET(GetCurrentThreadId, 1)
RET(GetPriorityClass, 0x20)
RET(SetPriorityClass, 1)
RET(GetThreadPriority, 0)
RET(SetThreadPriority, 1)
RET(ResumeThread, 1)
API(CreateThread) {
    plat_log("CreateThread start=%08x: not run yet", ARG(2));
    if (ARG(5)) wr32(ARG(5), 2);
    return 0x4000;
}
API(ExitProcess) { guest_stop("the game called ExitProcess(%u)", ARG(0)); return 0; }
API(TerminateProcess) { guest_stop("the game called TerminateProcess(%u)", ARG(1)); return 0; }
API(RaiseException) { guest_stop("the game raised exception %08x (not supported yet)", ARG(0)); return 0; }
API(RtlUnwind) { (void)c; guest_stop("exception unwinding (not supported yet)"); return 0; }
RET(UnhandledExceptionFilter, 1)
RET(SetUnhandledExceptionFilter, 0)
API(OutputDebugStringA) { plat_log("game debug: %s", GSTR(ARG(0))); return 0; }

static uint32_t tls[64], tls_next;
API(TlsAlloc) { (void)c; return tls_next < 64 ? tls_next++ : 0xffffffffu; }
API(TlsGetValue) { last_error = 0; return ARG(0) < 64 ? tls[ARG(0)] : 0; }
API(TlsSetValue) { if (ARG(0) < 64) tls[ARG(0)] = ARG(1); return 1; }
API(SetLastError) { last_error = ARG(0); return 0; }
RET(GetLastError, last_error)
RET(InitializeCriticalSection, 0)
RET(DeleteCriticalSection, 0)
RET(EnterCriticalSection, 0)
RET(LeaveCriticalSection, 0)
API(InterlockedIncrement) { uint32_t v = rd32(ARG(0)) + 1; wr32(ARG(0), v); return v; }
API(InterlockedDecrement) { uint32_t v = rd32(ARG(0)) - 1; wr32(ARG(0), v); return v; }
RET(OpenMutexA, 0)
RET(CreateMutexA, 0x5000)
RET(ReleaseMutex, 1)
RET(CreateProcessA, 0)

/* ---- time ------------------------------------------------------------- */
API(Sleep) { plat_sleep_ms(ARG(0)); return 0; }
API(QueryPerformanceFrequency) { wr64(ARG(0), 1000000u); return 1; }
API(QueryPerformanceCounter) { wr64(ARG(0), plat_us()); return 1; }

static uint64_t filetime_now(void) {
    return ((uint64_t)time(0) + 11644473600ull) * 10000000ull;
}
/* seconds to add to the world's time for the time on the wall */
static int64_t local_offset(void) {
#ifdef __vita__
    SceDateTime here, world;
    SceRtcTick a, b;
    sceRtcGetCurrentClockLocalTime(&here);
    sceRtcGetCurrentClockUtc(&world);
    sceRtcGetTick(&here, &a);
    sceRtcGetTick(&world, &b);
    return ((int64_t)(a.tick - b.tick) + (a.tick >= b.tick ? 500000 : -500000)) / 1000000;
#else
    time_t t = time(0);
    struct tm m = *gmtime(&t);
    m.tm_isdst = localtime(&t)->tm_isdst;
    return (int64_t)(t - mktime(&m));
#endif
}
static void systemtime(uint32_t o, time_t t, int local) {
    time_t shown = local ? t + (time_t)local_offset() : t;
    struct tm *m = gmtime(&shown);
    static struct tm epoch;              /* out-of-range times come back NULL */
    if (!m) { epoch.tm_year = 70; epoch.tm_mday = 1; m = &epoch; }
    wr16(o, (uint16_t)(m->tm_year + 1900)); wr16(o + 2, (uint16_t)(m->tm_mon + 1));
    wr16(o + 4, (uint16_t)m->tm_wday); wr16(o + 6, (uint16_t)m->tm_mday);
    wr16(o + 8, (uint16_t)m->tm_hour); wr16(o + 10, (uint16_t)m->tm_min);
    wr16(o + 12, (uint16_t)m->tm_sec); wr16(o + 14, 0);
}
API(GetLocalTime) { systemtime(ARG(0), time(0), 1); return 0; }
API(GetSystemTime) { systemtime(ARG(0), time(0), 0); return 0; }
API(GetSystemTimeAsFileTime) { wr64(ARG(0), filetime_now()); return 0; }
API(FileTimeToSystemTime) {
    systemtime(ARG(1), (time_t)(rd64(ARG(0)) / 10000000ull - 11644473600ull), 0);
    return 1;
}
API(FileTimeToLocalFileTime) { wr64(ARG(1), rd64(ARG(0))); return 1; }
API(FileTimeToDosDateTime) { wr16(ARG(1), 0x2a21); wr16(ARG(2), 0); return 1; }
API(GetFileTime) {
    int i;
    for (i = 1; i <= 3; i++)
        if (ARG(i)) wr64(ARG(i), filetime_now());
    return 1;
}
API(GetTimeZoneInformation) { memset(HOST(ARG(0)), 0, 172); return 0; }

/* ---- strings and locale (single-byte code page) ------------------------ */
RET(GetACP, 1252)
RET(GetOEMCP, 437)
API(GetCPInfo) {
    memset(HOST(ARG(1)), 0, 20);
    wr32(ARG(1), 1);
    wr8(ARG(1) + 4, '?');
    return 1;
}
static uint32_t wlen(uint32_t p) { uint32_t n = 0; while (rd16(p + 2 * n)) n++; return n; }

API(MultiByteToWideChar) {
    uint32_t src = ARG(2), dst = ARG(4), cap = ARG(5), i;
    uint32_t n = (int32_t)ARG(3) < 0 ? (uint32_t)strlen(GSTR(src)) + 1 : ARG(3);
    if (!cap) return n;
    if (n > cap) return 0;
    for (i = 0; i < n; i++) wr16(dst + 2 * i, rd8(src + i));
    return n;
}
API(WideCharToMultiByte) {
    uint32_t src = ARG(2), dst = ARG(4), cap = ARG(5), i;
    uint32_t n = (int32_t)ARG(3) < 0 ? wlen(src) + 1 : ARG(3);
    if (ARG(7)) wr32(ARG(7), 0);
    if (!cap) return n;
    if (n > cap) return 0;
    for (i = 0; i < n; i++) wr8(dst + i, rd16(src + 2 * i) < 256 ? (uint8_t)rd16(src + 2 * i) : '?');
    return n;
}
static uint16_t ctype1(unsigned ch) {
    uint16_t r = 0;
    if (ch > 127) return 0;
    if (isupper(ch)) r |= 1;
    if (islower(ch)) r |= 2;
    if (isdigit(ch)) r |= 4;
    if (isspace(ch)) r |= 8;
    if (ispunct(ch)) r |= 0x10;
    if (iscntrl(ch)) r |= 0x20;
    if (ch == ' ' || ch == '\t') r |= 0x40;
    if (isxdigit(ch)) r |= 0x80;
    if (isalpha(ch)) r |= 0x100;
    return r;
}
API(GetStringTypeW) {
    uint32_t src = ARG(1), n = (int32_t)ARG(2) < 0 ? wlen(src) + 1 : ARG(2), i;
    for (i = 0; i < n; i++) wr16(ARG(3) + 2 * i, ctype1(rd16(src + 2 * i)));
    return 1;
}
API(GetStringTypeA) {
    uint32_t src = ARG(2), n = (int32_t)ARG(3) < 0 ? (uint32_t)strlen(GSTR(src)) + 1 : ARG(3), i;
    for (i = 0; i < n; i++) wr16(ARG(4) + 2 * i, ctype1(rd8(src + i)));
    return 1;
}
static uint16_t mapcase(uint16_t ch, uint32_t flags) {
    if (ch > 127) return ch;
    if (flags & 0x100) return (uint16_t)tolower(ch);
    if (flags & 0x200) return (uint16_t)toupper(ch);
    return ch;
}
API(LCMapStringW) {
    uint32_t src = ARG(2), dst = ARG(4), cap = ARG(5), i;
    uint32_t n = (int32_t)ARG(3) < 0 ? wlen(src) + 1 : ARG(3);
    if (!cap) return n;
    if (n > cap) return 0;
    for (i = 0; i < n; i++) wr16(dst + 2 * i, mapcase(rd16(src + 2 * i), ARG(1)));
    return n;
}
API(LCMapStringA) {
    uint32_t src = ARG(2), dst = ARG(4), cap = ARG(5), i;
    uint32_t n = (int32_t)ARG(3) < 0 ? (uint32_t)strlen(GSTR(src)) + 1 : ARG(3);
    if (!cap) return n;
    if (n > cap) return 0;
    for (i = 0; i < n; i++) wr8(dst + i, (uint8_t)mapcase(rd8(src + i), ARG(1)));
    return n;
}
static uint32_t compare(CPU *c, int wide) {
    uint32_t a = ARG(2), b = ARG(4), i;
    uint32_t na = (int32_t)ARG(3) < 0 ? (wide ? wlen(a) : (uint32_t)strlen(GSTR(a))) : ARG(3);
    uint32_t nb = (int32_t)ARG(5) < 0 ? (wide ? wlen(b) : (uint32_t)strlen(GSTR(b))) : ARG(5);
    for (i = 0; i < na && i < nb; i++) {
        unsigned x = wide ? rd16(a + 2 * i) : rd8(a + i), y = wide ? rd16(b + 2 * i) : rd8(b + i);
        if (ARG(1) & 1) { x = mapcase((uint16_t)x, 0x100); y = mapcase((uint16_t)y, 0x100); }
        if (x != y) return x < y ? 1 : 3;
    }
    return na == nb ? 2 : na < nb ? 1 : 3;
}
API(CompareStringA) { return compare(c, 0); }
API(CompareStringW) { return compare(c, 1); }
API(lstrlenA) { return ARG(0) ? (uint32_t)strlen(GSTR(ARG(0))) : 0; }
API(lstrcpyA) { strcpy(GSTR(ARG(0)), GSTR(ARG(1))); return ARG(0); }

/* ---- registry: empty, writes accepted and forgotten for now ------------ */
API(RegOpenKeyExA) { plat_log("registry open %s", ARG(1) ? GSTR(ARG(1)) : ""); wr32(ARG(4), 0); return 2; }
API(RegCreateKeyExA) { wr32(ARG(7), 0x6000); if (ARG(8)) wr32(ARG(8), 1); return 0; }
RET(RegQueryValueExA, 2)
RET(RegSetValueExA, 0)
RET(RegCloseKey, 0)
RET(RegDeleteKeyA, 0)
RET(RegDeleteValueA, 0)
API(GetUserNameA) {
    if (rd32(ARG(1)) < 6) return 0;
    strcpy(GSTR(ARG(0)), "Vita");
    wr32(ARG(1), 5);
    return 1;
}

#define E(name) {#name, api_##name}
const Api g_api_kernel[] = {
    E(CreateFileA), E(ReadFile), E(WriteFile), E(SetFilePointer), E(GetFileSize), E(CloseHandle),
    E(FlushFileBuffers), E(SetEndOfFile), E(GetFileType), E(GetStdHandle), E(SetStdHandle),
    E(SetHandleCount), E(FindFirstFileA), E(FindNextFileA), E(FindClose), E(GetFileAttributesA),
    E(SetFileAttributesA), E(GetCurrentDirectoryA), E(SetCurrentDirectoryA), E(GetFullPathNameA),
    E(CreateDirectoryA), E(DeleteFileA), E(MoveFileA), E(GetDriveTypeA), E(GetVolumeInformationA),
    E(HeapCreate), E(HeapDestroy), E(HeapAlloc), E(HeapFree), E(HeapSize), E(HeapReAlloc),
    E(VirtualAlloc), E(VirtualFree), E(VirtualQuery), E(IsBadReadPtr), E(IsBadWritePtr),
    E(IsBadCodePtr), E(GlobalMemoryStatus), E(GlobalLock), E(GlobalUnlock), E(GetVersion),
    E(GetVersionExA), E(GetCommandLineA), E(GetStartupInfoA), E(GetModuleFileNameA),
    E(GetModuleHandleA), E(LoadLibraryA), E(FreeLibrary), E(GetProcAddress),
    E(GetEnvironmentStrings), E(GetEnvironmentStringsW), E(FreeEnvironmentStringsA),
    E(FreeEnvironmentStringsW), E(GetEnvironmentVariableA), E(SetEnvironmentVariableA),
    E(GetSystemInfo), E(GetCurrentProcess), E(GetCurrentThreadId), E(GetPriorityClass),
    E(SetPriorityClass), E(GetThreadPriority), E(SetThreadPriority), E(ResumeThread),
    E(CreateThread), E(ExitProcess), E(TerminateProcess), E(RaiseException), E(RtlUnwind),
    E(UnhandledExceptionFilter), E(SetUnhandledExceptionFilter), E(OutputDebugStringA),
    E(TlsAlloc), E(TlsGetValue), E(TlsSetValue), E(SetLastError), E(GetLastError),
    E(InitializeCriticalSection), E(DeleteCriticalSection), E(EnterCriticalSection),
    E(LeaveCriticalSection), E(InterlockedIncrement), E(InterlockedDecrement), E(OpenMutexA),
    E(CreateMutexA), E(ReleaseMutex), E(CreateProcessA), E(Sleep), E(QueryPerformanceFrequency),
    E(QueryPerformanceCounter), E(GetLocalTime), E(GetSystemTime), E(GetSystemTimeAsFileTime),
    E(FileTimeToSystemTime), E(FileTimeToLocalFileTime), E(FileTimeToDosDateTime), E(GetFileTime),
    E(GetTimeZoneInformation), E(GetACP), E(GetOEMCP), E(GetCPInfo), E(MultiByteToWideChar),
    E(WideCharToMultiByte), E(GetStringTypeW), E(GetStringTypeA), E(LCMapStringW),
    E(LCMapStringA), E(CompareStringA), E(CompareStringW), E(lstrlenA), E(lstrcpyA),
    E(RegOpenKeyExA), E(RegCreateKeyExA), E(RegQueryValueExA), E(RegSetValueExA), E(RegCloseKey),
    E(RegDeleteKeyA), E(RegDeleteValueA), E(GetUserNameA),
    {0, 0}
};
