/* PC test host: runs the translated game headless, in a relocated arena, so
 * the loader and stand-ins can be debugged quickly. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <stdlib.h>
#include "guest.h"
#include "input.h"

const char *g_game_dir, *g_user_dir;
static uint8_t *arena;
static unsigned lines;

void plat_log(const char *fmt, ...) {
    va_list ap;
    if (++lines > 20000) return;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
}
uint64_t plat_us(void) {
    LARGE_INTEGER t, f;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    return (uint64_t)t.QuadPart * 1000000u / (uint64_t)f.QuadPart;
}
void plat_sleep_ms(uint32_t ms) { Sleep(ms); }
uint32_t stage_clock(void) { return (uint32_t)plat_us(); }
void plat_mkdir(const char *path) { CreateDirectoryA(path, 0); }
int plat_listdir(const char *path, void (*cb)(const char *, int, uint32_t, void *), void *ctx) {
    char pat[1100];
    WIN32_FIND_DATAA d;
    HANDLE h;
    snprintf(pat, sizeof pat, "%s/*", path);
    h = FindFirstFileA(pat, &d);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() != ERROR_PATH_NOT_FOUND;
    do {
        if (strcmp(d.cFileName, ".") && strcmp(d.cFileName, ".."))
            cb(d.cFileName, (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0, d.nFileSizeLow, ctx);
    } while (FindNextFileA(h, &d));
    FindClose(h);
    return 1;
}

static LONG crash(EXCEPTION_POINTERS *e) {
    uintptr_t at = (uintptr_t)e->ExceptionRecord->ExceptionAddress;
    uintptr_t bad = e->ExceptionRecord->NumberParameters > 1 ? e->ExceptionRecord->ExceptionInformation[1] : 0;
    plat_log("CRASH code %08lx at host %08x, guest address touched %08x", e->ExceptionRecord->ExceptionCode,
             (unsigned)at, (unsigned)(bad - g_delta));
    return EXCEPTION_EXECUTE_HANDLER;
}

/* built with CL=/DPOOL_CHECK: runtime/pool.c compares itself with the original search */
static unsigned pool_checks, pool_wrong;
void pool_check(uint32_t found, uint32_t expected) {
    pool_checks++;
    if (found != expected && pool_wrong++ < 5) plat_log("POOL MISMATCH: %u, expected %u", found, expected);
}

/* SUMMONER_INPUT=<file> plays scripted button presses, see input_script */
void plat_pad(Pad *p) { if (getenv("SUMMONER_INPUT")) input_script(p, getenv("SUMMONER_INPUT")); }

static HANDLE main_thread;
static DWORD WINAPI watchdog(void *p) {
    int i;
    Sleep((DWORD)(uintptr_t)p * 1000);
    plat_log("still running after %u s, stopping the test", (unsigned)(uintptr_t)p);
    for (i = 0; i < 12; i++) {
        CONTEXT ctx;
        ctx.ContextFlags = CONTEXT_CONTROL;
        SuspendThread(main_thread);
        GetThreadContext(main_thread, &ctx);
        ResumeThread(main_thread);
        plat_log("sample %08x", (unsigned)ctx.Eip);
        Sleep(20);
    }
    if (pool_checks) printf("name table: %u lookups checked, %u wrong\n", pool_checks, pool_wrong);
    loader_report();
    ExitProcess(2);
}

/* SUMMONER_PROFILE=<ms>: sample where the game thread is for that long and write
 * each sample (address, then likely return addresses) to profile.bin */
static DWORD WINAPI profiler(void *p) {
    static uint32_t rec[1 + 63];
    uint32_t lo = (uint32_t)GetModuleHandleA(0), hi = lo + 0x4000000u;
    uint64_t end = plat_us() + (uint64_t)(uintptr_t)p * 1000;
    FILE *f = fopen("profile.bin", "wb");
    timeBeginPeriod(1);
    while (f && plat_us() < end) {
        CONTEXT ctx;
        MEMORY_BASIC_INFORMATION m;
        int n = 1;
        uint32_t a, stop;
        memset(rec, 0, sizeof rec);
        ctx.ContextFlags = CONTEXT_CONTROL;
        SuspendThread(main_thread);
        GetThreadContext(main_thread, &ctx);
        rec[0] = ctx.Eip;
        VirtualQuery((void *)ctx.Esp, &m, sizeof m);
        stop = (uint32_t)m.BaseAddress + (uint32_t)m.RegionSize;
        for (a = ctx.Esp & ~3u; a + 4 <= stop && n < 64; a += 4) {
            uint32_t v = *(uint32_t *)a;
            if (v >= lo && v < hi) rec[n++] = v;
        }
        ResumeThread(main_thread);
        fwrite(rec, sizeof rec, 1, f);
        Sleep(1);
    }
    if (f) fclose(f);
    return 0;
}

int main(int argc, char **argv) {
    int rc = 3;
    if (argc < 3) { puts("usage: host game_dir user_dir [seconds]"); return 1; }
    g_game_dir = argv[1];
    g_user_dir = argv[2];
    CreateDirectoryA(g_user_dir, 0);
    arena = VirtualAlloc(0, ARENA_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!arena) { puts("cannot allocate the arena"); return 1; }
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &main_thread, 0, FALSE,
                    DUPLICATE_SAME_ACCESS);
    CreateThread(0, 0, watchdog, (void *)(uintptr_t)(argc > 3 ? atoi(argv[3]) : 20), 0, 0);
    if (getenv("SUMMONER_PROFILE"))
        CreateThread(0, 0, profiler, (void *)(uintptr_t)atoi(getenv("SUMMONER_PROFILE")), 0, 0);
    __try {
        rc = loader_run(arena);
    } __except (crash(GetExceptionInformation())) {
    }
    return rc;
}
