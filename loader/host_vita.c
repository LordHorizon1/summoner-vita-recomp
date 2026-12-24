/* Vita host. Game files are read from ux0:data/summoner/game, everything the
 * game writes goes to ux0:data/summoner/user, the log to log.txt beside them. */
#include <psp2/ctrl.h>
#include <psp2/touch.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/cpu.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#include "guest.h"
#include "input.h"

/* keep newlib's own heap small: the guest arena needs most of the budget */
unsigned int _newlib_heap_size_user = 24 * 1024 * 1024;

const char *g_game_dir = "ux0:data/summoner/game";
const char *g_user_dir = "ux0:data/summoner/user";

/* The log. A write to the memory card can take half a second, so lines are only collected here and a thread of
 * its own writes them, every second or two. It ranks above the drawing helpers: they may be spinning when the
 * game hangs, and that is just when the log matters. */
static SceKernelLwMutexWork log_mutex;
static SceUID log_file = -1;
static char log_text[2][64 * 1024];
static volatile unsigned log_used, log_side, lines;
static volatile int log_busy;

void plat_log(const char *fmt, ...) {
    char line[1200];
    va_list ap;
    int n, m;
    if (log_file < 0) return;
    n = snprintf(line, sizeof line, "[%6.2f] ", (double)plat_us() / 1e6);
    va_start(ap, fmt);
    m = vsnprintf(line + n, sizeof line - (size_t)n - 1, fmt, ap);
    va_end(ap);
    if (m < 0) return;
    n = n + m > (int)sizeof line - 2 ? (int)sizeof line - 2 : n + m;
    line[n++] = '\n';
    sceKernelLockLwMutex(&log_mutex, 1, NULL);
    if (++lines <= 20000 && log_used + (unsigned)n <= sizeof log_text[0]) {
        memcpy(log_text[log_side] + log_used, line, (size_t)n);
        log_used += (unsigned)n;
    }
    sceKernelUnlockLwMutex(&log_mutex, 1);
}
static int log_thread(SceSize size, void *argp) {
    (void)size; (void)argp;
    for (;;) {
        unsigned n, side;
        int i;
        for (i = 0; i < 15 && log_busy != 2; i++) sceKernelDelayThread(100000);
        sceKernelLockLwMutex(&log_mutex, 1, NULL);
        n = log_used;
        side = log_side;
        log_used = 0;
        log_side ^= 1;
        sceKernelUnlockLwMutex(&log_mutex, 1);
        if (n) sceIoWrite(log_file, log_text[side], n);
        else if (log_busy == 2) log_busy = 0;
    }
    return 0;
}
/* before the program ends: wait (at most 3 s) until everything is on the card */
static void log_flush(void) {
    int i;
    log_busy = 2;
    for (i = 0; i < 30 && log_busy; i++) sceKernelDelayThread(100000);
}
static void log_open(void) {
    SceUID t;
    sceKernelCreateLwMutex(&log_mutex, "log", 0, 0, NULL);
    log_file = sceIoOpen("ux0:data/summoner/log.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    t = sceKernelCreateThread("log", log_thread, 0x10000100 - 15, 16 * 1024, 0,
                              SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2, NULL);
    if (t >= 0) sceKernelStartThread(t, 0, NULL);
}
uint32_t stage_clock(void) { return sceKernelGetProcessTimeLow(); }
uint64_t plat_us(void) { return sceKernelGetProcessTimeWide(); }
void plat_sleep_ms(uint32_t ms) { sceKernelDelayThread(ms ? ms * 1000 : 100); }
void plat_mkdir(const char *path) { sceIoMkdir(path, 0777); }

int plat_listdir(const char *path, void (*cb)(const char *, int, uint32_t, void *), void *ctx) {
    char dir[1100];
    SceIoDirent d;
    SceUID h;
    size_t n;
    snprintf(dir, sizeof dir, "%s", path);
    n = strlen(dir);
    while (n && dir[n - 1] == '/') dir[--n] = 0;
    h = sceIoDopen(dir);
    if (h < 0) return h != (SceUID)0x80010002;      /* ENOENT */
    for (;;) {
        memset(&d, 0, sizeof d);
        if (sceIoDread(h, &d) <= 0) break;
        if (strcmp(d.d_name, ".") && strcmp(d.d_name, ".."))
            cb(d.d_name, SCE_S_ISDIR(d.d_stat.st_mode), (uint32_t)d.d_stat.st_size, ctx);
    }
    sceIoDclose(h);
    return 1;
}

/* Rear pad stands in for L2/R2 (upper left and right) and L3/R3 (lower ones).
 * Only a quick tap counts, so fingers resting there do nothing. */
static uint32_t rear_taps(void) {
    static uint64_t began;
    static int down, x0, y0, moved, hold;
    static uint32_t tapped;
    SceTouchData t;
    if (hold && --hold) return tapped;              /* let the game see the press */
    memset(&t, 0, sizeof t);
    sceTouchPeek(SCE_TOUCH_PORT_BACK, &t, 1);
    if (t.reportNum == 1) {
        int x = t.report[0].x, y = t.report[0].y;
        if (!down) { down = 1; began = plat_us(); x0 = x; y0 = y; moved = 0; }
        if (x - x0 > 120 || x0 - x > 120 || y - y0 > 120 || y0 - y > 120) moved = 1;
    } else if (t.reportNum > 1) {
        down = moved = 1;                           /* a grip, not a tap */
    } else if (down) {
        down = 0;
        if (!moved && plat_us() - began < 250000) {
            tapped = y0 < 500 ? (x0 < 960 ? PAD_L2 : PAD_R2) : (x0 < 960 ? PAD_L3 : PAD_R3);
            hold = 3;
            return tapped;
        }
    }
    return 0;
}

void plat_pad(Pad *p) {
    static const uint32_t map[][2] = {
        {SCE_CTRL_CROSS, PAD_CROSS}, {SCE_CTRL_CIRCLE, PAD_CIRCLE}, {SCE_CTRL_SQUARE, PAD_SQUARE},
        {SCE_CTRL_TRIANGLE, PAD_TRIANGLE}, {SCE_CTRL_LTRIGGER, PAD_L}, {SCE_CTRL_RTRIGGER, PAD_R},
        {SCE_CTRL_UP, PAD_UP}, {SCE_CTRL_DOWN, PAD_DOWN}, {SCE_CTRL_LEFT, PAD_LEFT}, {SCE_CTRL_RIGHT, PAD_RIGHT},
        {SCE_CTRL_START, PAD_START}, {SCE_CTRL_SELECT, PAD_SELECT}};
    extern int g_scripted;
    static char script[128];
    SceCtrlData d;
    SceTouchData t;
    unsigned i;
    /* user/input.txt, only ever put there for a test, replaces the real buttons */
    if (!script[0]) {
        snprintf(script, sizeof script, "%s/input.txt", g_user_dir);
        g_scripted = input_script(p, script);
    }
    if (g_scripted) { input_script(p, script); return; }
    memset(&d, 0, sizeof d);
    d.lx = d.ly = d.rx = d.ry = 128;
    sceCtrlPeekBufferPositive(0, &d, 1);
    for (i = 0; i < sizeof map / sizeof *map; i++)
        if (d.buttons & map[i][0]) p->buttons |= map[i][1];
    p->lx = (d.lx - 127.5f) / 127.5f;
    p->ly = (d.ly - 127.5f) / 127.5f;
    p->rx = (d.rx - 127.5f) / 127.5f;
    p->ry = (d.ry - 127.5f) / 127.5f;
    p->buttons |= rear_taps();
    memset(&t, 0, sizeof t);
    sceTouchPeek(SCE_TOUCH_PORT_FRONT, &t, 1);
    if (t.reportNum == 1) {
        /* panel 1920x1088 over the screen; the 640x480 picture fills it */
        p->touch = 1;
        p->tx = t.report[0].x * 640.0f / 1920.0f;
        p->ty = t.report[0].y * 480.0f / 1088.0f;
    }
}

static int game_thread(SceSize size, void *argp) {
    void *arena = 0;
    SceUID block = sceKernelAllocMemBlock("guest", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, ARENA_SIZE, NULL);
    (void)size;
    (void)argp;
    if (block < 0 || sceKernelGetMemBlockBase(block, &arena) < 0) {
        plat_log("[RAM-bound] cannot allocate the %u MB guest arena: %08x", ARENA_SIZE >> 20, (unsigned)block);
        return 1;
    }
    plat_log("guest arena: %u MB at %p", ARENA_SIZE >> 20, arena);
    memset(arena, 0, ARENA_SIZE);
    return loader_run(arena);
}

/* The speed the processor really runs at, by timing a row of additions that each take one clock: overclocking
   plugins make the system report wrong numbers. The best of a few tries, as other threads can interrupt one. */
static int measured_clock(void) {
    unsigned best = ~0u;
    int k;
    for (k = 0; k < 4; k++) {
        unsigned n = 2000, x = 0;
        SceUInt64 t = sceKernelGetProcessTimeWide();
        __asm__ volatile("1:\n.rept 64\nadd %1, %1, #1\n.endr\nsubs %0, %0, #1\nbne 1b\n" : "+r"(n), "+r"(x) : : "cc");
        t = sceKernelGetProcessTimeWide() - t;
        if (t && t < best) best = (unsigned)t;
    }
    return (int)(2000u * 65u / best);
}

/* Ask for the console's own 444 MHz mode. Only ever raises the speed: a plugin's 500 MHz is left alone.
   Called again now and then, as sleep mode may put the clock back. */
void plat_raise_clock(void) {
    static int last = -1;
    int before = scePowerGetArmClockFrequency(), ret = 0, now;
    if (before < 444) ret = scePowerSetArmClockFrequency(444);
    now = scePowerGetArmClockFrequency();
    if (now != last || (before != now && before > 0))
        plat_log("CPU clock: was %d MHz, now %d MHz (asked for at least 444, answer %x); bus %d MHz, GPU %d MHz", before, now,
                 (unsigned)ret, scePowerGetBusClockFrequency(), scePowerGetGpuClockFrequency());
    last = now;
    plat_log("CPU clock measured: about %d MHz (the system says %d)", measured_clock(), now);
}

int main(void) {
    SceUID t;
    sceIoMkdir("ux0:data/summoner", 0777);
    sceIoMkdir(g_user_dir, 0777);
    log_open();
    plat_log("Summoner static recompilation, built " __DATE__ " " __TIME__);
    plat_raise_clock();
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, SCE_TOUCH_SAMPLING_STATE_START);
    /* translated code recurses on the host stack, so give it room */
    t = sceKernelCreateThread("game", game_thread, 0x10000100, 4 * 1024 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_0, NULL);
    if (t >= 0) {
        sceKernelStartThread(t, 0, NULL);
        sceKernelWaitThreadEnd(t, NULL, NULL);
    }
    plat_log("exiting");
    log_flush();
    sceKernelExitProcess(0);
    return 0;
}
