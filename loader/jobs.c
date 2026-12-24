#include <stdlib.h>
#include "guest.h"
#include "jobs.h"
#include "filecache.h"

#ifdef __vita__
#include <psp2/kernel/cpu.h>
#include <psp2/kernel/threadmgr.h>
typedef SceUID Sem;
#define LOAD_(p) __atomic_load_n(p, __ATOMIC_ACQUIRE)
#define STORE_(p, v) __atomic_store_n(p, v, __ATOMIC_RELEASE)
#define ADD_(p, v) __atomic_fetch_add(p, v, __ATOMIC_ACQ_REL)
static int cas(volatile uint32_t *p, uint32_t was, uint32_t now) {
    return __atomic_compare_exchange_n(p, &was, now, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
#define WAKE() __asm__ volatile("dsb\n\tsev")
#define REST() __asm__ volatile("wfe")
#define FENCE() __atomic_thread_fence(__ATOMIC_SEQ_CST)
#define NAP(s) sceKernelWaitSema(s, 1, NULL)
#define CALL_UP(s) sceKernelSignalSema(s, 1)
#define SPIN() __asm__ volatile("yield")
#else
#include <windows.h>
#include <intrin.h>
typedef HANDLE Sem;
#define LOAD_(p) (*(p))
#define STORE_(p, v) InterlockedExchange((volatile LONG *)(p), (LONG)(v))
#define ADD_(p, v) InterlockedExchangeAdd((volatile LONG *)(p), (LONG)(v))
static int cas(volatile uint32_t *p, uint32_t was, uint32_t now) {
    return InterlockedCompareExchange((volatile LONG *)p, (LONG)now, (LONG)was) == (LONG)was;
}
#define WAKE() ((void)0)
#define REST() _mm_pause()
#define FENCE() MemoryBarrier()
#define NAP(s) WaitForSingleObject(s, INFINITE)
#define CALL_UP(s) ReleaseSemaphore(s, 1, 0)
#define SPIN() _mm_pause()
#endif

#define HELPERS 2
/* ticket: job number in the high half, next part in the low half. A part is claimed by raising it, which fails
 * if the job has changed meanwhile, and the job cannot change while a claimed part is unfinished. */
static volatile uint32_t ticket, parts_, done, open_;
static void (*volatile fn_)(const void *, int);
static const void *volatile ctx_;
static Sem sem[HELPERS];
static int helpers;
static uint32_t busy_us[HELPERS + 1], n_jobs, n_parts[HELPERS + 1];

/* do parts of the current job until none are left */
static int work(int who) {
    int did = 0;
    for (;;) {
        uint32_t t = LOAD_(&ticket), k = t & 0xffff;
        if (k >= LOAD_(&parts_)) return did;
        if (!cas(&ticket, t, t + 1)) continue;
        fn_(ctx_, (int)k);
        did++;
        n_parts[who]++;
        ADD_(&done, 1);
    }
}

/* A helper without work may wait for more only for a moment, then it must give up its core. While it held on for as
 * long as a picture was being drawn, a thread ranking below it could be cut off in the middle of a read from the
 * memory card; the game then waited for the card, and the helper for the game: a freeze (24 December, after loading a
 * saved game, until the PS button stopped the helpers). */
#define PATIENCE 150u           /* microseconds */
static volatile uint32_t napping[HELPERS];

static void helper(int who) {
    int me = who - 1;
    for (;;) {
        uint32_t since;
        NAP(sem[me]);
        since = stage_clock();
        while (LOAD_(&open_)) {
            uint32_t t = stage_clock();
            if (work(who)) { since = stage_clock(); busy_us[who] += since - t; WAKE(); continue; }
            if (t - since < PATIENCE) { SPIN(); continue; }
            /* say so first, then look once more: whoever hands out work does it the other way round */
            STORE_(&napping[me], 1);
            FENCE();
            if (!work(who) && LOAD_(&open_)) NAP(sem[me]);
            STORE_(&napping[me], 0);
            WAKE();
            since = stage_clock();
        }
    }
}

#ifdef __vita__
static int entry(SceSize n, void *arg) { (void)n; helper(*(int *)arg); return 0; }
#else
static DWORD WINAPI entry(void *arg) { helper((int)(intptr_t)arg); return 0; }
#endif

/* A thousand times a second another core notes which function the game is in; the log lists the most frequent. */
volatile uint32_t g_where;
#define SLOTS 1024
static struct { uint32_t fn, n; } samples[SLOTS];
static uint32_t n_samples;
/* The same thread watches for trouble, once a millisecond:
 * - no new picture for 6 seconds: write down where everything is, several times, so a freeze can be explained;
 * - a picture that took over 70 ms, or one stand-in that took over 40 ms: write down what it was. */
extern const char *volatile g_import;
extern volatile uint32_t g_import_calls;
void guest_where(char *line, int room);
void guest_recent(char *line, int room);
volatile uint32_t g_pictures;
static void hang_report(uint32_t ticks) {
    static char line[1000];
    const char *in = g_import;
    plat_log("HANG: no new picture for %u s after picture %u; in function %x, stand-in %s (call %u)", ticks / 1000000, g_pictures, g_where,
             in ? in : "none", g_import_calls);
    guest_where(line, sizeof line);
    plat_log("HANG: %s", line);
    guest_recent(line, sizeof line);
    plat_log("HANG: last stand-ins:%s", line);
    plat_log("HANG: shared work open %u, ticket %x, parts %u, done %u", open_, ticket, parts_, done);
    plat_log("HANG: helpers napping %u %u; menu pictures: %s", napping[0], napping[1], cache_doing());
}
static void watch(uint32_t f) {
    static uint32_t picture, call, ticks, call_ticks, looks, seen[256], next_report = 6000000, told;
    static const char *in;
    static uint64_t last;
    uint64_t now = plat_us();
    /* time since the last look, but never much: the console may have been asleep */
    uint32_t c = g_import_calls, p = g_pictures, past = now - last > 50000 ? 50000 : (uint32_t)(now - last);
    last = now;
    if (c != call) {
        if (call_ticks > 40000 && in && strcmp(in, "SwapBuffers") && strcmp(in, "Sleep") && told < 400) {
            told++;
            plat_log("slow: %s took about %u ms (picture %u)", in, call_ticks / 1000, p);
        }
        call = c;
        call_ticks = 0;
        in = g_import;
    } else call_ticks += past;
    if (p == picture) {
        seen[looks++ & 255] = f;
        ticks += past;
        if (p && ticks >= next_report) {
            hang_report(ticks);
            next_report += next_report < 9000000 ? 1000000 : next_report < 1000000000 ? next_report : 0;
        }
        return;
    }
    if (next_report > 6000000) plat_log("HANG: over after %u ms", ticks / 1000);
    else if (ticks > 70000 && p > 20 && told < 400) {
        char line[160];
        uint32_t n = looks < 256 ? looks : 256, i, k, j;
        int at = 0;
        line[0] = 0;
        for (k = 0; k < 6; k++) {
            uint32_t best = 0, count = 0;
            for (i = 0; i < n; i++) {
                uint32_t same = 0;
                if (seen[i] == ~0u) continue;
                for (j = i; j < n; j++) same += seen[j] == seen[i];
                if (same > count) count = same, best = seen[i];
            }
            if (count < 3) break;
            for (i = 0; i < n; i++) if (seen[i] == best) seen[i] = ~0u;
            at += snprintf(line + at, sizeof line - (size_t)at, " %x %u", best, count);
        }
        told++;
        plat_log("slow: picture %u took about %u ms; the last %u looks:%s", p, ticks / 1000, n, line);
    }
    picture = p;
    ticks = looks = 0;
    next_report = 6000000;
}
static void sampler(void) {
    for (;;) {
        uint32_t f = g_where, i = (f >> 2) * 2654435761u >> 22, k;
#ifdef __vita__
        sceKernelDelayThread(997);
#else
        Sleep(1);
#endif
        watch(g_where);
        for (k = 0; k < SLOTS && samples[i].fn != f && samples[i].n; k++) i = (i + 1) % SLOTS;
        if (k == SLOTS) continue;
        samples[i].fn = f;
        samples[i].n++;
        n_samples++;
    }
}
static void report_samples(void) {
    char line[1024];
    uint32_t total = n_samples ? n_samples : 1, i, k;
    int n = 0;
    for (k = 0; k < 30; k++) {
        uint32_t best = 0;
        for (i = 1; i < SLOTS; i++) if (samples[i].n > samples[best].n) best = i;
        if (samples[best].n * 200 < total) break;
        n += snprintf(line + n, sizeof line - n, " %x %u.%u", samples[best].fn, samples[best].n * 100 / total, samples[best].n * 1000 / total % 10);
        samples[best].n = 0;
    }
    line[n] = 0;
    plat_log("    where the main core is, percent:%s", line);
    n_samples = 0;
    memset(samples, 0, sizeof samples);
}
#ifdef __vita__
static int sampler_entry(SceSize n, void *arg) { (void)n; (void)arg; sampler(); return 0; }
#else
static DWORD WINAPI sampler_entry(void *arg) { (void)arg; sampler(); return 0; }
#endif

void jobs_start(void) {
    int i;
    if (helpers || getenv("SUMMONER_ONE_CORE")) return;
    for (i = 0; i < HELPERS; i++) {
#ifdef __vita__
        int who = i + 1;
        SceUID t;
        sem[i] = sceKernelCreateSema("helper", 0, 0, 1, NULL);
        t = sceKernelCreateThread("helper", entry, 0x10000100, 64 * 1024, 0, i ? SCE_KERNEL_CPU_MASK_USER_2 : SCE_KERNEL_CPU_MASK_USER_1, NULL);
        if (sem[i] < 0 || t < 0 || sceKernelStartThread(t, sizeof who, &who) < 0) {
            plat_log("helper on core %d not started: %x %x", who, (unsigned)sem[i], (unsigned)t);
            break;
        }
#else
        sem[i] = CreateSemaphoreA(0, 0, 1, 0);
        CreateThread(0, 0, entry, (void *)(intptr_t)(i + 1), 0, 0);
#endif
        helpers++;
    }
    plat_log("processor cores used for drawing: %d", helpers + 1);
#ifdef __vita__
    {   /* on the fourth core if CapUnlocker allows it */
        SceUID t = sceKernelCreateThread("sampler", sampler_entry, 0x10000100 - 10, 64 * 1024, 0, SCE_KERNEL_CPU_MASK_SYSTEM, NULL);
        int fourth = t >= 0 && sceKernelStartThread(t, 0, NULL) >= 0;
        plat_log("fourth core: %s (%x)", fourth ? "available" : "not available", (unsigned)t);
        if (!fourth) {
            t = sceKernelCreateThread("sampler", sampler_entry, 0x10000100 - 10, 64 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
            if (t >= 0) sceKernelStartThread(t, 0, NULL);
        }
    }
#else
    CreateThread(0, 0, sampler_entry, 0, 0, 0);
#endif
}

void jobs_begin(void) {
    int i;
    if (!helpers || open_) return;
    STORE_(&open_, 1);
    for (i = 0; i < helpers; i++) CALL_UP(sem[i]);
}
void jobs_end(void) { STORE_(&open_, 0); WAKE(); }

void jobs_run(void (*fn)(const void *, int), const void *ctx, int parts) {
    int i;
    uint32_t t;
    if (parts > 1 && !open_) jobs_begin();
    if (!open_ || parts < 2) {
        for (i = 0; i < parts; i++) fn(ctx, i);
        return;
    }
    t = stage_clock();
    n_jobs++;
    /* close the old ticket before the job behind it changes */
    STORE_(&ticket, ((ticket >> 16) + 1) << 16 | 0xffff);
    fn_ = fn;
    ctx_ = ctx;
    STORE_(&done, 0);
    STORE_(&parts_, (uint32_t)parts);
    STORE_(&ticket, ((ticket >> 16) + 1) << 16);
    FENCE();
    for (i = 0; i < helpers; i++) if (LOAD_(&napping[i])) CALL_UP(sem[i]);
    WAKE();
    work(0);
    while (LOAD_(&done) != (uint32_t)parts) REST();
    busy_us[0] += stage_clock() - t;
}

void jobs_report(unsigned frames) {
    plat_log("    shared work per frame: %u jobs; main core %u us (%u parts), core 2 %u us (%u), core 3 %u us (%u)", n_jobs / frames,
             busy_us[0] / frames, n_parts[0] / frames, busy_us[1] / frames, n_parts[1] / frames, busy_us[2] / frames, n_parts[2] / frames);
    memset(busy_us, 0, sizeof busy_us);
    memset(n_parts, 0, sizeof n_parts);
    n_jobs = 0;
    report_samples();
}
