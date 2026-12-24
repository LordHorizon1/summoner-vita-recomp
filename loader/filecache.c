/* Pictures of the menus, kept in memory. The game reads the art of a page again every time it is opened, up to 2 MB
 * from the memory card, and stands still meanwhile. What is read while a menu is up is kept here under file, place
 * and size (the game always asks for the same pieces); a list of it is saved, and at the next start those pieces are
 * read ahead, a little at a time, while the player walks around. Only pack files, which never change. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "guest.h"
#include "filecache.h"

#define G_SCREEN 0x5bd814u
#define POOL (24u * 1024 * 1024)
#define AHEAD (14u * 1024 * 1024)       /* so much of the pool is filled ahead of time */
#define MAX_PIECES 4096
#define MAX_NAMES 12
#define STEP (32u * 1024)

typedef struct { uint32_t name, at, size, place; } Piece;      /* size 0: free */
static Piece pieces[MAX_PIECES];        /* a ring, oldest at first_, in the order of their places */
static int first_, count_;
static uint8_t *pool;
static uint32_t top;                    /* where the next piece goes */
static char names[MAX_NAMES][300];
static int name_count;
static int new_pieces;                  /* some are not on the list yet */
static unsigned hits, hit_bytes, misses, ahead_pieces, ahead_bytes;
/* what the reading thread is doing, for the log when the game hangs */
static const char *volatile doing = "not started";
const char *cache_doing(void) { return doing; }

#ifdef __vita__
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/sysmem.h>
static SceKernelLwMutexWork mutex;
#define LOCK sceKernelLockLwMutex(&mutex, 1, NULL)
#define UNLOCK sceKernelUnlockLwMutex(&mutex, 1)
static uint8_t *get_pool(void) {
    void *p = 0;
    SceUID b = sceKernelAllocMemBlock("menu pictures", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, POOL, NULL);
    if (b < 0 || sceKernelGetMemBlockBase(b, &p) < 0) { plat_log("[RAM-bound] no room to keep menu pictures: %08x", (unsigned)b); return 0; }
    return p;
}
#else
#include <windows.h>
static CRITICAL_SECTION mutex;
#define LOCK EnterCriticalSection(&mutex)
#define UNLOCK LeaveCriticalSection(&mutex)
static uint8_t *get_pool(void) { return malloc(POOL); }
#endif

/* the pages of the menu; not the saved games, during which whole levels are loaded */
static int page_up(void) {
    uint32_t s = rd32(G_SCREEN);
    return s >= 1 && s <= 12 && s != 4 && s != 8 && s != 9;
}
static int name_of(const char *path) {
    int i;
    for (i = 0; i < name_count; i++) if (!strcmp(names[i], path)) return i;
    if (name_count == MAX_NAMES || strlen(path) >= sizeof names[0]) return -1;
    strcpy(names[name_count], path);
    return name_count++;
}
static Piece *find(int name, uint32_t at, uint32_t size) {
    int i;
    for (i = 0; i < count_; i++) {
        Piece *p = &pieces[(first_ + i) % MAX_PIECES];
        if (p->at == at && p->size == size && p->name == (uint32_t)name) return p;
    }
    return 0;
}
/* room for a piece at the top of the pool; the oldest ones in the way are dropped */
static Piece *add(int name, uint32_t at, uint32_t size) {
    Piece *p;
    if (size > POOL / 4) return 0;
    if (top + size > POOL) {                    /* back to the start: whatever lies beyond the top goes first */
        while (count_ && pieces[first_].place >= top) first_ = (first_ + 1) % MAX_PIECES, count_--;
        top = 0;
    }
    while (count_ && (count_ == MAX_PIECES || (pieces[first_].place < top + size && pieces[first_].place + pieces[first_].size > top)))
        first_ = (first_ + 1) % MAX_PIECES, count_--;
    p = &pieces[(first_ + count_++) % MAX_PIECES];
    p->name = (uint32_t)name; p->at = at; p->size = size; p->place = top;
    top += size;
    return p;
}

/* a read of the game from a pack file: 1 when it was served from memory (the caller moves the file on) */
int cache_get(const char *path, uint32_t at, void *to, uint32_t size) {
    Piece *p = 0;
    int name;
    if (!pool || !size) return 0;
    LOCK;
    name = name_of(path);
    if (name >= 0) p = find(name, at, size);
    if (p) memcpy(to, pool + p->place, size), hits++, hit_bytes += size;
    else misses++;
    UNLOCK;
    return p != 0;
}
void cache_put(const char *path, uint32_t at, const void *from, uint32_t size) {
    Piece *p;
    int name;
    if (!pool || !size || !page_up()) return;
    LOCK;
    name = name_of(path);
    if (name >= 0 && !find(name, at, size) && (p = add(name, at, size)) != 0) memcpy(pool + p->place, from, size), new_pieces = 1;
    UNLOCK;
}

static void list_path(char *out, size_t n) { snprintf(out, n, "%s/menu_pictures.txt", g_user_dir); }
static void save_list(void) {
    static Piece copy[MAX_PIECES];
    char path[600];
    FILE *f;
    int i, n;
    uint32_t sum = 0;
    LOCK;
    for (n = 0; n < count_; n++) copy[n] = pieces[(first_ + n) % MAX_PIECES];
    new_pieces = 0;
    UNLOCK;
    list_path(path, sizeof path);
    f = fopen(path, "w");
    if (!f) return;
    for (i = n; i > 0 && sum + copy[i - 1].size < AHEAD; i--) sum += copy[i - 1].size;
    for (; i < n; i++) fprintf(f, "%u %u %s\n", (unsigned)copy[i].at, (unsigned)copy[i].size, names[copy[i].name]);
    fclose(f);
}
static void load_list(void) {
    static char step[STEP];
    char path[600], line[400], name[300], open_name[300] = "";
    FILE *list, *f = 0;
    unsigned at, size;
    list_path(path, sizeof path);
    plat_log("menu pictures: reading ahead begins");
    list = fopen(path, "r");
    if (!list) return;
    while (fgets(line, sizeof line, list)) {
        uint8_t *whole;
        uint32_t got = 0;
        Piece *p;
        int id, known;
        if (sscanf(line, "%u %u %299[^\r\n]", &at, &size, name) != 3 || !size || size > POOL / 4) continue;
        if (ahead_bytes + size > AHEAD) break;
        if (strcmp(name, open_name)) {
            if (f) fclose(f);
            f = fopen(name, "rb");
            if (f) setvbuf(f, 0, _IONBF, 0);
            strcpy(open_name, name);
        }
        LOCK; id = name_of(name); known = id < 0 || find(id, at, size) != 0; UNLOCK;
        if (!f || known || !(whole = malloc(size))) continue;
        fseek(f, (long)at, SEEK_SET);
        while (got < size) {                    /* small steps: the game and the music use the card too */
            uint32_t n = size - got < STEP ? size - got : STEP;
            doing = "waiting for play";
            while (rd32(G_SCREEN) != 0) plat_sleep_ms(200);
            doing = "reading ahead";
            if (fread(step, 1, n, f) != n) break;
            memcpy(whole + got, step, n);
            got += n;
            plat_sleep_ms(6);
        }
        if (got == size) {
            LOCK;
            if (!find(id, at, size) && (p = add(id, at, size)) != 0) memcpy(pool + p->place, whole, size), ahead_pieces++, ahead_bytes += size;
            UNLOCK;
        }
        free(whole);
    }
    if (f) fclose(f);
    fclose(list);
    plat_log("menu pictures read ahead: %u pieces, %u KB", ahead_pieces, ahead_bytes >> 10);
}
static void keeper(void) {
    int quiet = 0;
    doing = "waiting for play";
    while (quiet < 12) { plat_sleep_ms(250); quiet = rd32(G_SCREEN) == 0 && rd32(0x5fcc88u) ? quiet + 1 : 0; }     /* 3 s in play */
    load_list();
    for (;;) {
        doing = "idle";
        plat_sleep_ms(500);
        if (!new_pieces || rd32(G_SCREEN) != 0) continue;
        doing = "saving the list";
        save_list();
        plat_log("menu pictures: %u reads from memory (%u KB), %u from the card; %u KB kept", hits, hit_bytes >> 10, misses, top >> 10);
    }
}
#ifdef __vita__
static int run(SceSize n, void *arg) { (void)n; (void)arg; keeper(); return 0; }
#else
static DWORD WINAPI run(void *arg) { (void)arg; keeper(); return 0; }
#endif
void cache_start(void) {
    if (pool || !(pool = get_pool())) return;
#ifdef __vita__
    {
        SceUID t;
        sceKernelCreateLwMutex(&mutex, "pictures", 0, 0, NULL);
        /* above the drawing helpers, or they can cut it off while it holds the memory card */
        t = sceKernelCreateThread("pictures", run, 0x10000100 - 5, 32 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2, NULL);
        if (t < 0 || sceKernelStartThread(t, 0, NULL) < 0) plat_log("picture thread not started: %x", (unsigned)t);
    }
#else
    InitializeCriticalSection(&mutex);
    CreateThread(0, 0, run, 0, 0, 0);
#endif
}
