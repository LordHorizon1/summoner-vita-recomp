/* Sound. The game talks to DirectSound (buffers it fills and starts), to the Windows wave file reader (mmio)
 * and to the Windows ADPCM decoder; all three are provided here. Everything that plays is mixed by a thread
 * of its own, away from the game's core. Music is fed by the game itself from a timer four times a second. */
#include <math.h>
#include <stdlib.h>
#include "guest.h"
#include "sound.h"
#include "movie.h"

#ifdef __vita__
#include <psp2/audioout.h>
#include <psp2/kernel/threadmgr.h>
static SceKernelLwMutexWork mutex;
typedef SceKernelLwMutexWork Lock;
#define TAKE(m) sceKernelLockLwMutex(m, 1, NULL)
#define GIVE(m) sceKernelUnlockLwMutex(m, 1)
#define LOCK() sceKernelLockLwMutex(&mutex, 1, NULL)
#define UNLOCK() sceKernelUnlockLwMutex(&mutex, 1)
#else
#include <windows.h>
static CRITICAL_SECTION mutex;
typedef CRITICAL_SECTION Lock;
#define TAKE(m) EnterCriticalSection(m)
#define GIVE(m) LeaveCriticalSection(m)
#define LOCK() EnterCriticalSection(&mutex)
#define UNLOCK() LeaveCriticalSection(&mutex)
#undef E_FAIL
#undef E_NOINTERFACE
#undef DSERR_CONTROLUNAVAIL
#endif

#define API(name) static uint32_t api_##name(CPU *c)
#define RET(name, value) API(name) { (void)c; return (value); }
#define E_FAIL 0x80004005u
#define E_NOINTERFACE 0x80004002u
#define E_BADPARAM 0x80070057u
#define BUFFERLOST 0x88780096u

#define OUT_RATE 48000          /* the only rate of the Vita's main sound port */
#define OUT_FRAMES 1024         /* 21 ms at a time */

uint32_t guest_call(CPU *c, uint32_t fn, int n, const uint32_t *args);     /* user32.c */
FILE *game_file_open(const char *name);                                    /* kernel32.c */
void game_file_close(FILE *f);

/* ---- buffers ---------------------------------------------------------- */
typedef struct { uint32_t at, size; int refs; } Data;       /* samples in guest memory; copies share them */
typedef struct {
    int used, refs;
    Data *data;
    uint32_t rate, own_rate;
    int channels, bits, frame;  /* frame: bytes for one moment in time */
    int stream;                 /* filled a bit at a time while it plays */
    int playing, loop;
    uint32_t pos, frac;         /* playing position in frames, and 1/65536ths of one */
    uint32_t fed;               /* stream: byte up to which it has been filled */
    int32_t volume, pan;        /* hundredths of a decibel */
    int32_t left, right;        /* the same as factors, 32768 = 1 */
} Buffer;
#define MAX_BUFFERS 400
static Buffer buffers[MAX_BUFFERS];
static int started;
static uint32_t mix_us, mix_blocks, mix_voices, peak_us;

static void set_gain(Buffer *b) {
    float l = b->pan > 0 ? (float)-b->pan : 0, r = b->pan < 0 ? (float)b->pan : 0;
    b->left = b->volume <= -10000 ? 0 : (int32_t)(32767.0f * powf(10.0f, ((float)b->volume + l) / 2000.0f));
    b->right = b->volume <= -10000 ? 0 : (int32_t)(32767.0f * powf(10.0f, ((float)b->volume + r) / 2000.0f));
}

static int32_t mix[OUT_FRAMES * 2];
/* The two inner loops, in plain C and for the Vita's vector unit; both give the same numbers.
 * resample: n moments from s on, frac/65536 of a sample in, straight lines between the samples.
 * add: to the mix, with the volume left and right. Volumes stay below 32768 so they fit in 16 bits. */
static void resample_c(const int16_t *s, int channels, uint32_t x, uint32_t step, int n, int16_t *to) {
    int i, k;
    for (i = 0; i < n; i++, x += step)
        for (k = 0; k < channels; k++) {
            int32_t a = s[(x >> 16) * (uint32_t)channels + (uint32_t)k], z = s[((x >> 16) + 1) * (uint32_t)channels + (uint32_t)k];
            *to++ = (int16_t)(a + ((z - a) * (int32_t)((x & 0xffff) >> 1) >> 15));
        }
}
static void add_c(const int16_t *s, int channels, int32_t l, int32_t r, int n, int32_t *to) {
    int i;
    for (i = 0; i < n; i++, s += channels, to += 2) {
        to[0] += s[0] * l >> 15;
        to[1] += s[channels - 1] * r >> 15;
    }
}
#ifdef __ARM_NEON
#include <arm_neon.h>
static void resample(const int16_t *s, int channels, uint32_t x, uint32_t step, int n, int16_t *to) {
    uint32x4_t fx = {x, x + step, x + 2 * step, x + 3 * step}, fstep = vdupq_n_u32(4 * step), low = vdupq_n_u32(0xffff);
    if (channels == 1)
        for (; n >= 4; n -= 4, to += 4) {
            int32x4_t f = vreinterpretq_s32_u32(vshrq_n_u32(vandq_u32(fx, low), 1));
            int32x2_t p = vdup_n_s32(0), q = p;
            int16x4x2_t az;
            p = vld1_lane_s32((const int32_t *)(s + (x >> 16)), p, 0); x += step;
            p = vld1_lane_s32((const int32_t *)(s + (x >> 16)), p, 1); x += step;
            q = vld1_lane_s32((const int32_t *)(s + (x >> 16)), q, 0); x += step;
            q = vld1_lane_s32((const int32_t *)(s + (x >> 16)), q, 1); x += step;
            az = vuzp_s16(vreinterpret_s16_s32(p), vreinterpret_s16_s32(q));
            vst1_s16(to, vmovn_s32(vaddw_s16(vshrq_n_s32(vmulq_s32(vsubl_s16(az.val[1], az.val[0]), f), 15), az.val[0])));
            fx = vaddq_u32(fx, fstep);
        }
    else
        for (; n >= 4; n -= 4, to += 8) {
            int32x4_t f = vreinterpretq_s32_u32(vshrq_n_u32(vandq_u32(fx, low), 1));
            int32x4x2_t ff = vzipq_s32(f, f);
            int32x2x2_t u, v;
            int32x2_t a, b, c, d;
            int16x4_t p, z;
            a = vreinterpret_s32_s16(vld1_s16(s + (x >> 16) * 2)); x += step;
            b = vreinterpret_s32_s16(vld1_s16(s + (x >> 16) * 2)); x += step;
            c = vreinterpret_s32_s16(vld1_s16(s + (x >> 16) * 2)); x += step;
            d = vreinterpret_s32_s16(vld1_s16(s + (x >> 16) * 2)); x += step;
            u = vtrn_s32(a, b);
            v = vtrn_s32(c, d);
            p = vreinterpret_s16_s32(u.val[0]); z = vreinterpret_s16_s32(u.val[1]);
            vst1_s16(to, vmovn_s32(vaddw_s16(vshrq_n_s32(vmulq_s32(vsubl_s16(z, p), ff.val[0]), 15), p)));
            p = vreinterpret_s16_s32(v.val[0]); z = vreinterpret_s16_s32(v.val[1]);
            vst1_s16(to + 4, vmovn_s32(vaddw_s16(vshrq_n_s32(vmulq_s32(vsubl_s16(z, p), ff.val[1]), 15), p)));
            fx = vaddq_u32(fx, fstep);
        }
    if (n > 0) resample_c(s, channels, x, step, n, to);
}
static void add(const int16_t *s, int channels, int32_t l, int32_t r, int n, int32_t *to) {
    int16x8_t vl = vdupq_n_s16((int16_t)l), vr = vdupq_n_s16((int16_t)r);
    for (; n >= 8; n -= 8, s += 8 * channels, to += 16) {
        int16x8x2_t v;
        int32x4x2_t m = vld2q_s32(to), h = vld2q_s32(to + 8);
        if (channels == 2) v = vld2q_s16(s);
        else v.val[0] = v.val[1] = vld1q_s16(s);
        v.val[0] = vqdmulhq_s16(v.val[0], vl);
        v.val[1] = vqdmulhq_s16(v.val[1], vr);
        m.val[0] = vaddw_s16(m.val[0], vget_low_s16(v.val[0]));
        m.val[1] = vaddw_s16(m.val[1], vget_low_s16(v.val[1]));
        h.val[0] = vaddw_s16(h.val[0], vget_high_s16(v.val[0]));
        h.val[1] = vaddw_s16(h.val[1], vget_high_s16(v.val[1]));
        vst2q_s32(to, m);
        vst2q_s32(to + 8, h);
    }
    if (n > 0) add_c(s, channels, l, r, n, to);
}
static void clip(const int32_t *s, int16_t *to, int n) {
    for (; n >= 8; n -= 8, s += 8, to += 8)
        vst1q_s16(to, vcombine_s16(vqmovn_s32(vld1q_s32(s)), vqmovn_s32(vld1q_s32(s + 4))));
}
#else
#define resample resample_c
#define add add_c
static void clip(const int32_t *s, int16_t *to, int n) {
    int i;
    for (i = 0; i < n; i++) to[i] = (int16_t)(s[i] > 32767 ? 32767 : s[i] < -32768 ? -32768 : s[i]);
}
#endif

/* the vector loops against the plain ones, on made-up samples; once, when sound starts */
static void check_loops(void) {
    static int16_t s[1000], a[602], b[602];
    static int32_t ma[602], mb[602];
    uint32_t seed = 1, i, k, wrong = 0, us[2] = {0, 0};
    for (i = 0; i < 1000; i++) { seed = seed * 1103515245u + 12345u; s[i] = i % 7 ? (int16_t)(seed >> 16) : (int16_t)(i & 1 ? 32767 : -32768); }
    for (k = 0; k < 40; k++) {
        int ch = 1 + (int)(k & 1), n = 301 - (int)(k % 9);
        uint32_t step = 20000 + k * 1500, x = k * 1637 & 0xffff;
        int32_t l = (int32_t)(k * 840), r = 32767 - (int32_t)(k * 700);
        uint64_t t = plat_us(), u;
        memset(ma, 0, sizeof ma);
        memset(mb, 0, sizeof mb);
        resample_c(s + (k & 3), ch, x, step, n, a);
        add_c(a, ch, l, r, n, ma);
        u = plat_us();
        us[0] += (uint32_t)(u - t);
        resample(s + (k & 3), ch, x, step, n, b);
        add(b, ch, l, r, n, mb);
        us[1] += (uint32_t)(plat_us() - u);
        wrong += memcmp(a, b, (size_t)(n * ch) * 2) || memcmp(ma, mb, sizeof ma);
    }
    plat_log("sound loops checked: %u of 40 wrong; plain %u us, vector %u us", wrong, us[0], us[1]);
}

/* add one buffer to the mix */
static void mix_buffer(Buffer *b) {
    static int16_t tmp[OUT_FRAMES * 2];
    const int16_t *s = (const int16_t *)HOST(b->data->at);
    uint32_t total = b->data->size / (uint32_t)b->frame, pos = b->pos, frac = b->frac;
    uint32_t step = (uint32_t)(((uint64_t)b->rate << 16) / OUT_RATE), room = 0xffffffffu;
    int32_t l = b->left, r = b->right;
    int i = 0, silent = !l && !r;
    if (!total) { b->playing = 0; return; }
    if (!step) return;
    if (b->stream) {
        /* stay behind what has been filled in: while the game is busy loading, silence and not old music */
        uint32_t fed = b->fed / (uint32_t)b->frame % total;
        room = fed > pos ? fed - pos : fed + total - pos;
        room = room > 128 ? room - 128 : 0;
    }
    if (pos >= total) pos = 0;
    while (i < OUT_FRAMES) {
        /* as many moments as fit before the last sample, and before the end of what has been filled in */
        uint64_t n = (((uint64_t)(total - 1 - pos) << 16) + step - 1 - (pos < total - 1 ? frac : 0)) / step;
        uint32_t moved, next;
        if (pos >= total - 1) n = 0;
        if (n > (uint32_t)(OUT_FRAMES - i)) n = (uint32_t)(OUT_FRAMES - i);
        if (room != 0xffffffffu) {
            uint64_t m = (((uint64_t)room + 1 << 16) - 1 - frac) / step;
            if (n > m) n = m;
        }
        if (n) {
            if (!silent) {
                resample(s + pos * (uint32_t)b->channels, b->channels, frac, step, (int)n, tmp);
                add(tmp, b->channels, l, r, (int)n, mix + 2 * i);
            }
            i += (int)n;
            moved = (uint32_t)((frac + (uint64_t)step * n) >> 16);
            frac = (uint32_t)(frac + (uint64_t)step * n) & 0xffff;
        } else {
            /* the last sample leads to the first one, or to itself */
            int k;
            next = pos + 1 < total ? pos + 1 : b->loop ? 0 : pos;
            for (k = 0; k < 2; k++) {
                uint32_t at = b->channels == 2 ? (uint32_t)k : 0, ch = (uint32_t)b->channels;
                int32_t a = s[pos * ch + at], z = s[next * ch + at];
                mix[2 * i + k] += (a + ((z - a) * (int32_t)(frac >> 1) >> 15)) * (k ? r : l) >> 15;
            }
            i++;
            frac += step;
            moved = frac >> 16;
            frac &= 0xffff;
            if (moved > room) break;
        }
        if (room != 0xffffffffu) room -= moved;
        pos += moved;
        if (pos >= total) {
            if (!b->loop) { b->playing = 0; pos = frac = 0; break; }
            pos %= total;
        }
    }
    b->pos = pos;
    b->frac = frac;
}

#ifdef MIX_CHECK
/* build with -DMIX_CHECK: the mixer as it was, run beside the new one */
static void mix_buffer_old(Buffer *b, int32_t *mix) {
    const int16_t *s = (const int16_t *)HOST(b->data->at);
    uint32_t total = b->data->size / (uint32_t)b->frame, pos = b->pos, frac = b->frac, end = total, i;
    uint32_t step = (uint32_t)(((uint64_t)b->rate << 16) / OUT_RATE), room = 0xffffffffu;
    int32_t l = b->left, r = b->right;
    if (!total) { b->playing = 0; return; }
    if (b->stream) {
        uint32_t fed = b->fed / (uint32_t)b->frame % total;
        room = fed > pos ? fed - pos : fed + total - pos;
        room = room > 128 ? room - 128 : 0;
    }
    if (pos >= total) pos = 0;
    for (i = 0; i < OUT_FRAMES; i++) {
        uint32_t next = pos + 1;
        int32_t f = (int32_t)(frac >> 1), a, z, gone;
        if (next >= end) next = b->loop ? 0 : pos;
        if (b->channels == 2) {
            a = s[pos * 2]; z = s[next * 2];
            mix[i * 2] += (a + ((z - a) * f >> 15)) * l >> 15;
            a = s[pos * 2 + 1]; z = s[next * 2 + 1];
            mix[i * 2 + 1] += (a + ((z - a) * f >> 15)) * r >> 15;
        } else {
            a = s[pos]; z = s[next];
            a += (z - a) * f >> 15;
            mix[i * 2] += a * l >> 15;
            mix[i * 2 + 1] += a * r >> 15;
        }
        frac += step;
        gone = (int32_t)(frac >> 16);
        frac &= 0xffff;
        if ((uint32_t)gone > room) break;
        room -= (uint32_t)gone;
        pos += (uint32_t)gone;
        if (pos >= end) {
            if (!b->loop) { b->playing = 0; pos = frac = 0; break; }
            pos %= total;
        }
    }
    b->pos = pos;
    b->frac = frac;
}
static void mix_both(Buffer *b) {
    static int32_t was[OUT_FRAMES * 2];
    static uint32_t checks, wrong;
    Buffer old = *b;
    memcpy(was, mix, sizeof mix);
    mix_buffer(b);
    mix_buffer_old(&old, was);
    if (memcmp(was, mix, sizeof mix) || old.pos != b->pos || old.frac != b->frac || old.playing != b->playing) {
        if (wrong++ < 10) plat_log("MIX DIFFERS: rate %u stream %d loop %d pos %u/%u old %u frac %u/%u playing %d/%d", b->rate, b->stream, b->loop,
                                   b->pos, b->data->size / b->frame, old.pos, b->frac, old.frac, b->playing, old.playing);
    }
    if (++checks % 5000 == 0) plat_log("mixer check: %u sounds mixed both ways, %u differ", checks, wrong);
}
#define mix_buffer mix_both
#endif

static void mix_block(int16_t *out) {
    uint64_t t = plat_us();
    int i;
    memset(mix, 0, sizeof mix);
    for (i = 0; i < MAX_BUFFERS; i++) {
        if (!buffers[i].playing) continue;
        LOCK();                 /* one sound at a time, so the game never waits long */
        if (buffers[i].used && buffers[i].playing && buffers[i].bits == 16) { mix_buffer(&buffers[i]); mix_voices++; }
        UNLOCK();
    }
    clip(mix, out, OUT_FRAMES * 2);
    t = plat_us() - t;
    mix_us += (uint32_t)t;
    if (t > peak_us) peak_us = (uint32_t)t;
    mix_blocks++;
}

static int16_t out[2][OUT_FRAMES * 2];
#ifdef __vita__
static int player(SceSize n, void *arg) {
    int port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, OUT_FRAMES, OUT_RATE, SCE_AUDIO_OUT_MODE_STEREO), k = 0;
    (void)n; (void)arg;
    if (port < 0) { plat_log("sound port not opened: %x", (unsigned)port); return 0; }
    plat_log("sound port open");
    for (;; k ^= 1) {
#ifdef MOVIES
        if (!movie_mix(out[k], OUT_FRAMES))
#endif
        mix_block(out[k]);
        if (sceAudioOutOutput(port, out[k]) < 0) sceKernelDelayThread(20000);
    }
}
#else
/* on the PC nothing is heard: SUMMONER_SOUND names a file for the samples */
static DWORD WINAPI player(void *arg) {
    FILE *f = getenv("SUMMONER_SOUND") ? fopen(getenv("SUMMONER_SOUND"), "wb") : 0;
    uint64_t begin = plat_us(), blocks = 0;
    (void)arg;
    for (;; blocks++) {
        while (plat_us() - begin < blocks * OUT_FRAMES * 1000000 / OUT_RATE) Sleep(2);
        mix_block(out[0]);
        if (f) { fwrite(out[0], 1, sizeof out[0], f); fflush(f); }
    }
}
#endif

/* ---- music is read ahead ---------------------------------------------- */
/* The game reads the next quarter second of music itself, in the middle of a frame, and the memory card can
 * keep it waiting for half a second. So a thread reads on in the file, some six seconds, and the game only copies. */
#define RING (128 * 1024)
#define PIECE (16 * 1024)
typedef struct {
    Lock file;                  /* held while the file itself is used */
    FILE *f;                    /* 0: not in use */
    uint32_t base, head, tail;  /* place in the file at the start; bytes read from the card, and given to the game */
    int end;
    uint8_t ring[RING];
} Ahead;
static Ahead ahead[2];
static uint32_t ahead_given, ahead_missed;
static void read_ahead(void) {
    for (;;) {
        int i, did = 0;
        for (i = 0; i < 2; i++) {
            Ahead *a = &ahead[i];
            TAKE(&a->file);
            if (a->f && !a->end) {
                uint32_t used;
                LOCK(); used = a->head - a->tail; UNLOCK();
                if (used + PIECE <= RING) {
                    uint32_t n = (uint32_t)fread(a->ring + a->head % RING, 1, PIECE, a->f);
                    if (n < PIECE) a->end = 1;
                    LOCK(); a->head += n; UNLOCK();
                    did = 1;
                }
            }
            GIVE(&a->file);
        }
        if (!did) plat_sleep_ms(30);
    }
}
static Ahead *ahead_of(FILE *f) { return !f ? 0 : ahead[0].f == f ? &ahead[0] : ahead[1].f == f ? &ahead[1] : 0; }
/* the game wants the file itself: stop reading ahead, with the file where the game believes it is */
static void ahead_leave(FILE *f) {
    Ahead *a = ahead_of(f);
    if (!a) return;
    TAKE(&a->file);
    fseek(f, (long)(a->base + a->tail), SEEK_SET);
    a->f = 0;
    GIVE(&a->file);
}
static void ahead_start(FILE *f) {
    Ahead *a = !ahead[0].f ? &ahead[0] : !ahead[1].f ? &ahead[1] : 0;
    if (!a || !started) return;
    TAKE(&a->file);
    a->base = (uint32_t)ftell(f);
    a->head = a->tail = 0;
    a->end = 0;
    a->f = f;
    GIVE(&a->file);
}
/* 1: the game got its bytes without touching the card */
static int ahead_take(FILE *f, uint8_t *to, uint32_t n) {
    Ahead *a = ahead_of(f);
    uint32_t at, first;
    if (!a) return 0;
    LOCK(); first = a->head - a->tail; UNLOCK();
    if (first < n) { ahead_missed++; ahead_leave(f); return 0; }
    at = a->tail % RING;
    first = n < RING - at ? n : RING - at;
    memcpy(to, a->ring + at, first);
    memcpy(to + first, a->ring, n - first);
#ifdef MIX_CHECK
    {   /* the same bytes straight from the file */
        static uint8_t same[RING];
        static uint32_t checks, wrong;
        TAKE(&a->file);
        fseek(f, (long)(a->base + a->tail), SEEK_SET);
        if (fread(same, 1, n, f) != n || memcmp(same, to, n)) wrong++;
        fseek(f, (long)(a->base + a->head), SEEK_SET);
        GIVE(&a->file);
        if (++checks % 50 == 0) plat_log("music check: %u pieces compared, %u differ", checks, wrong);
    }
#endif
    LOCK(); a->tail += n; UNLOCK();
    ahead_given++;
    return 1;
}
#ifdef __vita__
static int reader(SceSize n, void *arg) { (void)n; (void)arg; read_ahead(); return 0; }
#else
static DWORD WINAPI reader(void *arg) { (void)arg; read_ahead(); return 0; }
#endif

static void start(void) {
    if (started) return;
    started = 1;
    check_loops();
#ifdef __vita__
    {
        SceUID t;
        sceKernelCreateLwMutex(&mutex, "sound", 0, 0, NULL);
        sceKernelCreateLwMutex(&ahead[0].file, "music", 0, 0, NULL);
        sceKernelCreateLwMutex(&ahead[1].file, "music", 0, 0, NULL);
        t = sceKernelCreateThread("music", reader, 0x10000100 - 12, 32 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2, NULL);
        if (t < 0 || sceKernelStartThread(t, 0, NULL) < 0) plat_log("music thread not started: %x", (unsigned)t);
        /* before the drawing helpers in importance: it is short, and late sound is heard at once */
        t = sceKernelCreateThread("sound", player, 0x10000100 - 20, 32 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
        if (t < 0 || sceKernelStartThread(t, 0, NULL) < 0) plat_log("sound thread not started: %x", (unsigned)t);
    }
#else
    InitializeCriticalSection(&mutex);
    InitializeCriticalSection(&ahead[0].file);
    InitializeCriticalSection(&ahead[1].file);
    CreateThread(0, 0, reader, 0, 0, 0);
    CreateThread(0, 0, player, 0, 0, 0);
#endif
}

void sound_report(unsigned frames) {
    if (!started || !frames) return;
    plat_log("    sound: %u us per frame on its own thread, longest %u us, %u.%u sounds at once", mix_us / frames, peak_us,
             mix_blocks ? mix_voices / mix_blocks : 0, mix_blocks ? mix_voices * 10 / mix_blocks % 10 : 0);
    plat_log("    memory of the game: at most %u of %u KB so far", gheap_peak() / 1024, (G_HEAP_END - G_HEAP) / 1024);
    plat_log("    music: %u pieces were ready, %u were not", ahead_given, ahead_missed);
    mix_us = mix_blocks = mix_voices = peak_us = 0;
}

/* ---- DirectSound ------------------------------------------------------ */
/* a guest object: function table, number of the buffer */
static uint32_t make_object(const char *const *names, int n, uint32_t *table, uint32_t number) {
    uint32_t o = gheap_alloc(8, 1);
    int i;
    if (!*table) {
        *table = gheap_alloc((uint32_t)n * 4, 1);
        for (i = 0; i < n; i++) wr32(*table + 4 * (uint32_t)i, import_token(names[i]));
    }
    wr32(o, *table);
    wr32(o + 4, number);
    return o;
}
static uint32_t new_buffer(Buffer **out_b) {
    static const char *const names[21] = {
        "dsb_QueryInterface", "dsb_AddRef", "dsb_Release", "dsb_GetCaps", "dsb_GetCurrentPosition", "dsb_GetFormat", "dsb_GetVolume",
        "dsb_GetPan", "dsb_GetFrequency", "dsb_GetStatus", "dsb_Initialize", "dsb_Lock", "dsb_Play", "dsb_SetCurrentPosition",
        "dsb_SetFormat", "dsb_SetVolume", "dsb_SetPan", "dsb_SetFrequency", "dsb_Stop", "dsb_Unlock", "dsb_Restore"};
    static uint32_t table;
    uint32_t i;
    for (i = 0; i < MAX_BUFFERS && buffers[i].used; i++) {}
    if (i == MAX_BUFFERS) return 0;
    memset(&buffers[i], 0, sizeof buffers[i]);
    buffers[i].refs = 1;
    *out_b = &buffers[i];
    return make_object(names, 21, &table, i);
}
#define SELF() (&buffers[rd32(ARG(0) + 4) % MAX_BUFFERS])

API(DirectSoundCreate) {
    static const char *const names[11] = {
        "ds_QueryInterface", "ds_AddRef", "ds_Release", "ds_CreateSoundBuffer", "ds_GetCaps", "ds_DuplicateSoundBuffer",
        "ds_SetCooperativeLevel", "ds_Compact", "ds_GetSpeakerConfig", "ds_SetSpeakerConfig", "ds_Initialize"};
    static uint32_t table;
    start();
    wr32(ARG(1), make_object(names, 11, &table, 0));
    plat_log("sound: started");
    return 0;
}
API(ds_QueryInterface) { wr32(ARG(2), 0); return E_NOINTERFACE; }
RET(ds_AddRef, 1)
API(ds_Release) { gheap_free(ARG(0)); return 0; }
API(ds_CreateSoundBuffer) {
    uint32_t d = ARG(1), flags = rd32(d + 4), size = rd32(d + 8), format = rd32(d + 16), o;
    Buffer *b;
    if (!(flags & 1) && !format) return E_BADPARAM;
    o = new_buffer(&b);
    if (!o) return E_FAIL;
    b->own_rate = b->rate = format ? rd32(format + 4) : 22050;
    b->channels = format ? rd16(format + 2) : 2;
    b->bits = format ? rd16(format + 14) : 16;
    b->frame = b->channels * b->bits / 8;
    if (b->frame < 1 || b->channels > 2) { gheap_free(o); return E_BADPARAM; }
    b->stream = !(flags & 3);
    if (flags & 1) size = 0;
    b->data = calloc(1, sizeof *b->data);
    b->data->refs = 1;
    b->data->size = size;
    b->data->at = size ? gheap_alloc(size + 8, 1) : 0;
    if (size && !b->data->at) {
        plat_log("[RAM-bound] no room for a sound of %u bytes", size);
        free(b->data);
        gheap_free(o);
        return E_FAIL;
    }
    set_gain(b);
    LOCK();
    b->used = 1;
    UNLOCK();
    wr32(ARG(2), o);
    return 0;
}
API(ds_GetCaps) { memset(HOST(ARG(1) + 4), 0, rd32(ARG(1)) >= 96 ? 92 : 0); return 0; }
API(ds_DuplicateSoundBuffer) {
    Buffer *from = &buffers[rd32(ARG(1) + 4) % MAX_BUFFERS], *b;
    uint32_t o = new_buffer(&b);
    if (!o || !from->used) return E_FAIL;
    LOCK();
    *b = *from;
    b->refs = 1;
    b->playing = 0;
    b->pos = b->frac = 0;
    b->data->refs++;
    UNLOCK();
    wr32(ARG(2), o);
    return 0;
}
RET(ds_SetCooperativeLevel, 0)
RET(ds_Compact, 0)
API(ds_GetSpeakerConfig) { wr32(ARG(1), 4); return 0; }
RET(ds_SetSpeakerConfig, 0)
RET(ds_Initialize, 0)

API(dsb_QueryInterface) { wr32(ARG(2), 0); return E_NOINTERFACE; }
API(dsb_AddRef) { return (uint32_t)++SELF()->refs; }
API(dsb_Release) {
    Buffer *b = SELF();
    uint32_t samples = 0;
    if (!b->used) return 0;
    if (--b->refs > 0) return (uint32_t)b->refs;
    LOCK();
    b->used = b->playing = 0;
    if (!--b->data->refs) { samples = b->data->at; free(b->data); }
    b->data = 0;
    UNLOCK();
    if (samples) gheap_free(samples);
    gheap_free(ARG(0));
    return 0;
}
API(dsb_GetCaps) {
    wr32(ARG(1) + 4, 0xE2);     /* never "3D": the game then places its sounds left and right itself */
    wr32(ARG(1) + 8, SELF()->data->size);
    wr32(ARG(1) + 12, 0);
    wr32(ARG(1) + 16, 0);
    return 0;
}
API(dsb_GetCurrentPosition) {
    Buffer *b = SELF();
    uint32_t at = b->pos * (uint32_t)b->frame;
    if (ARG(1)) wr32(ARG(1), at);
    if (ARG(2)) wr32(ARG(2), b->data->size ? (at + 64u * (uint32_t)b->frame) % b->data->size : 0);
    return 0;
}
API(dsb_GetFormat) {
    Buffer *b = SELF();
    uint32_t f = ARG(1);
    if (f && ARG(2) >= 18) {
        wr16(f, 1); wr16(f + 2, (uint16_t)b->channels); wr32(f + 4, b->own_rate);
        wr32(f + 8, b->own_rate * (uint32_t)b->frame); wr16(f + 12, (uint16_t)b->frame); wr16(f + 14, (uint16_t)b->bits); wr16(f + 16, 0);
    }
    if (ARG(3)) wr32(ARG(3), 18);
    return 0;
}
API(dsb_GetVolume) { wr32(ARG(1), (uint32_t)SELF()->volume); return 0; }
API(dsb_GetPan) { wr32(ARG(1), (uint32_t)SELF()->pan); return 0; }
API(dsb_GetFrequency) { wr32(ARG(1), SELF()->rate); return 0; }
API(dsb_GetStatus) {
    Buffer *b = SELF();
    wr32(ARG(1), b->playing ? b->loop ? 5u : 1u : 0u);
    return 0;
}
RET(dsb_Initialize, 0)
API(dsb_Lock) {
    Buffer *b = SELF();
    uint32_t at = ARG(1), n = ARG(2), size = b->data->size, first;
    if (ARG(7) & 1) at = b->pos * (uint32_t)b->frame;
    if (ARG(7) & 2) n = size;
    if (!size || at >= size || n > size) return E_BADPARAM;
    first = n < size - at ? n : size - at;
    wr32(ARG(3), b->data->at + at);
    wr32(ARG(4), first);
    if (ARG(5)) wr32(ARG(5), n > first ? b->data->at : 0);
    if (ARG(6)) wr32(ARG(6), n - first);
    return 0;
}
API(dsb_Unlock) {
    Buffer *b = SELF();
    uint32_t n = ARG(2) + (ARG(3) ? ARG(4) : 0);
    if (b->stream && b->data->size && n) {
        LOCK();
        b->fed = (ARG(1) - b->data->at + n) % b->data->size;
        UNLOCK();
    }
    return 0;
}
API(dsb_Play) {
    Buffer *b = SELF();
    LOCK();
    b->loop = (int)(ARG(3) & 1);
    b->playing = b->data->size != 0;
    UNLOCK();
    return 0;
}
API(dsb_SetCurrentPosition) {
    Buffer *b = SELF();
    LOCK();
    b->pos = ARG(1) / (uint32_t)b->frame;
    b->frac = 0;
    UNLOCK();
    return 0;
}
RET(dsb_SetFormat, 0)
API(dsb_SetVolume) { Buffer *b = SELF(); b->volume = (int32_t)ARG(1) > 0 ? 0 : (int32_t)ARG(1); set_gain(b); return 0; }
API(dsb_SetPan) { Buffer *b = SELF(); b->pan = (int32_t)ARG(1); set_gain(b); return 0; }
API(dsb_SetFrequency) { Buffer *b = SELF(); b->rate = ARG(1) ? ARG(1) : b->own_rate; return 0; }
API(dsb_Stop) { Buffer *b = SELF(); LOCK(); b->playing = 0; UNLOCK(); return 0; }
RET(dsb_Restore, 0)

/* ---- timers: run by the game's own thread, once a frame ---------------- */
static struct { uint32_t fn, user, period; uint64_t due; int periodic; } timers[32];
API(timeSetEvent) {
    int i;
    for (i = 0; i < 32 && timers[i].fn; i++) {}
    if (i == 32) return 0;
    timers[i].fn = ARG(2);
    timers[i].user = ARG(3);
    timers[i].period = ARG(0);
    timers[i].periodic = (int)(ARG(4) & 1);
    timers[i].due = plat_us() + (uint64_t)ARG(0) * 1000;
    return (uint32_t)i + 1;
}
API(timeKillEvent) { if (ARG(0) - 1 < 32) timers[ARG(0) - 1].fn = 0; return 0; }
void sound_timers(CPU *c) {
    static int inside;
    uint64_t now = plat_us();
    int i;
    if (inside) return;
    inside = 1;
    for (i = 0; i < 32; i++) {
        uint32_t args[5] = {0, 0, 0, 0, 0}, fn = timers[i].fn;
        if (!fn || now < timers[i].due) continue;
        timers[i].due = now + (uint64_t)timers[i].period * 1000;
        if (!timers[i].periodic) timers[i].fn = 0;
        args[0] = (uint32_t)i + 1;
        args[2] = timers[i].user;
        guest_call(c, fn, 5, args);
    }
    inside = 0;
}

/* ---- wave files ------------------------------------------------------- */
#define MAX_MMIO 64
static FILE *mmio[MAX_MMIO];
static FILE *mm(uint32_t h) { return h - 0x5000u < MAX_MMIO ? mmio[h - 0x5000u] : 0; }
static FILE *mm_itself(uint32_t h) { FILE *f = mm(h); ahead_leave(f); return f; }
API(mmioOpenA) {
    int i;
    for (i = 0; i < MAX_MMIO && mmio[i]; i++) {}
    if (i == MAX_MMIO) { plat_log("too many sound files open"); return 0; }
    mmio[i] = game_file_open(GSTR(ARG(0)));
    if (!mmio[i]) { plat_log("sound file not found: %s", GSTR(ARG(0))); return 0; }
    return 0x5000u + (uint32_t)i;
}
API(mmioClose) {
    FILE *f = mm_itself(ARG(0));
    if (f) { game_file_close(f); mmio[ARG(0) - 0x5000u] = 0; }
    return 0;
}
API(mmioSeek) {
    FILE *f = mm_itself(ARG(0));
    if (!f || fseek(f, (long)(int32_t)ARG(1), ARG(2) == 0 ? SEEK_SET : ARG(2) == 1 ? SEEK_CUR : SEEK_END)) return 0xffffffffu;
    return (uint32_t)ftell(f);
}
API(mmioRead) {
    FILE *f = mm_itself(ARG(0));
    return f ? (uint32_t)fread(HOST(ARG(1)), 1, ARG(2), f) : 0xffffffffu;
}
/* go into the next chunk, or into the first one with the wanted name inside its parent */
API(mmioDescend) {
    FILE *f = mm_itself(ARG(0));
    uint32_t info = ARG(1), parent = ARG(2), want = rd32(info), head[3], at, end = 0xffffffffu;
    if (!f) return 5;
    if (parent) end = rd32(parent + 12) + rd32(parent + 4);
    for (;;) {
        at = (uint32_t)ftell(f);
        if (at >= end || fread(head, 1, 8, f) != 8) return 265;     /* chunk not found */
        if (!(ARG(3) & 0x10) || head[0] == want) break;
        if (fseek(f, (long)(head[1] + (head[1] & 1)), SEEK_CUR)) return 265;
    }
    wr32(info, head[0]);
    wr32(info + 4, head[1]);
    wr32(info + 8, 0);
    wr32(info + 12, at + 8);
    wr32(info + 16, 0);
    if (head[0] == 0x46464952u || head[0] == 0x5453494Cu) {          /* RIFF, LIST */
        if (fread(&head[2], 1, 4, f) != 4) return 265;
        wr32(info + 8, head[2]);
    }
#ifndef __vita__
    /* tests: SUMMONER_SHORT_MUSIC=1 makes the music end after some 18 seconds */
    if (head[0] == 0x61746164u && head[1] > 1000000 && getenv("SUMMONER_SHORT_MUSIC")) {
        plat_log("music starts, %u bytes, cut short", head[1]);
        wr32(info + 4, 400 * 1024);
    }
#endif
    return 0;
}
API(mmioAscend) {
    FILE *f = mm_itself(ARG(0));
    uint32_t n = rd32(ARG(1) + 4);
    return f && !fseek(f, (long)(rd32(ARG(1) + 12) + n + (n & 1)), SEEK_SET) ? 0 : 5;
}

/* 0x567350(file, bytes, to, chunk, &got): the game copies out of the reader's own buffer byte by byte */
void sound_read(CPU *c) {
    FILE *f = mm(ARG(0));
    uint32_t n = ARG(1), chunk = ARG(3), left = rd32(chunk + 4);
    if (n > left) n = left;
    wr32(chunk + 4, left - n);
    c->r[EAX] = 0;
    if (!ahead_take(f, HOST(ARG(2)), n)) {
        if (!f || fread(HOST(ARG(2)), 1, n, f) != n) { n = 0; c->r[EAX] = 0xffffffffu; }
        else if (left > 300000 && !ahead_of(f)) ahead_start(f);         /* only music is that long */
    }
    wr32(ARG(4), n);
    c->r[ESP] += 4;
}

/* ---- Microsoft ADPCM --------------------------------------------------- */
/* The game's own wrappers around the Windows decoder are replaced; the "decoder" is simply the format. */
typedef struct { uint32_t channels, align, frames; uint32_t coefs, n; } Adpcm;
static Adpcm adpcm(uint32_t fmt) {
    Adpcm a;
    a.channels = rd16(fmt + 2) == 2 ? 2 : 1;
    a.align = rd16(fmt + 12);
    if (a.align <= 7 * a.channels) a.align = 7 * a.channels + 1;
    a.frames = (a.align - 7 * a.channels) * 2 / a.channels + 2;
    a.n = rd16(fmt + 20);
    a.coefs = fmt + 22;
    return a;
}

/* 0x566e20(format, &plain format to fill in, &decoder, bits) */
void sound_open(CPU *c) {
    uint32_t src = ARG(0), dst = ARG(1), bits = ARG(3) & 0xffff, align = rd16(src + 2) * bits / 8, rate = rd32(src + 4);
    wr16(dst, 1);
    wr16(dst + 2, rd16(src + 2));
    wr32(dst + 4, rate);
    wr32(dst + 8, rate * align);
    wr16(dst + 12, (uint16_t)align);
    wr16(dst + 14, (uint16_t)bits);
    wr16(dst + 16, 0);
    wr32(ARG(2), src);
    c->r[EAX] = bits == 16 && rd16(src) == 2 ? 0 : 0xffffffffu;
    c->r[ESP] += 4;
}
void sound_close(CPU *c) { c->r[EAX] = 0; c->r[ESP] += 4; }

static uint32_t decoded_frames(const Adpcm *a, uint32_t bytes) {
    uint32_t rest = bytes % a->align, n = bytes / a->align * a->frames;
    return rest >= 7 * a->channels ? n + (rest - 7 * a->channels) * 2 / a->channels + 2 : n;
}
/* 0x566f80(decoder, decoded bytes): encoded bytes that fit in them; 0x566fb0: the reverse */
void sound_encoded_size(CPU *c) {
    Adpcm a = adpcm(ARG(0));
    c->r[EAX] = ARG(1) / (a.frames * 2 * a.channels) * a.align;
    c->r[ESP] += 4;
}
void sound_decoded_size(CPU *c) {
    Adpcm a = adpcm(ARG(0));
    c->r[EAX] = decoded_frames(&a, ARG(1)) * 2 * a.channels;
    c->r[ESP] += 4;
}

static void decode_block(const Adpcm *a, const uint8_t *p, uint32_t bytes, int16_t *to, uint32_t frames) {
    static const int16_t scale[16] = {230, 230, 230, 230, 307, 409, 512, 614, 768, 614, 512, 409, 307, 230, 230, 230};
    int32_t c1[2], c2[2], delta[2], s1[2], s2[2];
    uint32_t n = a->channels, i, k, total;
    for (k = 0; k < n; k++) {
        uint32_t w = p[k] < a->n ? p[k] : 0;
        c1[k] = (int16_t)rd16(a->coefs + 4 * w);
        c2[k] = (int16_t)rd16(a->coefs + 4 * w + 2);
        delta[k] = (int16_t)(p[n + 2 * k] | p[n + 2 * k + 1] << 8);
        s1[k] = (int16_t)(p[3 * n + 2 * k] | p[3 * n + 2 * k + 1] << 8);
        s2[k] = (int16_t)(p[5 * n + 2 * k] | p[5 * n + 2 * k + 1] << 8);
    }
    for (k = 0; k < n; k++) {
        if (frames > 0) to[k] = (int16_t)s2[k];
        if (frames > 1) to[n + k] = (int16_t)s1[k];
    }
    if (frames <= 2) return;
    total = (frames - 2) * n;
    if (total > (bytes - 7 * n) * 2) total = (bytes - 7 * n) * 2;
    p += 7 * n;
    to += 2 * n;
    for (i = 0; i < total; i++) {
        int32_t code = i & 1 ? p[i >> 1] & 15 : p[i >> 1] >> 4, v;
        k = i & (n - 1);
        v = ((s1[k] * c1[k] + s2[k] * c2[k]) >> 8) + (code & 8 ? code - 16 : code) * delta[k];
        v = v > 32767 ? 32767 : v < -32768 ? -32768 : v;
        s2[k] = s1[k];
        s1[k] = v;
        to[i] = (int16_t)v;
        delta[k] = delta[k] * scale[code] >> 8;
        if (delta[k] < 16) delta[k] = 16;
    }
}
/* 0x566ed0(decoder, from, bytes, to, room, &bytes written, &bytes used) */
void sound_decode(CPU *c) {
    Adpcm a = adpcm(ARG(0));
    const uint8_t *from = (const uint8_t *)HOST(ARG(1));
    uint32_t n = ARG(2), room = ARG(4) / (2 * a.channels), used = 0, made = 0;
    int16_t *to = (int16_t *)HOST(ARG(3));
    while (n - used >= 7 * a.channels && made < room) {
        uint32_t bytes = n - used < a.align ? n - used : a.align, frames = decoded_frames(&a, bytes);
        if (bytes == a.align) frames = a.frames;
        if (frames > room - made) frames = room - made;
        decode_block(&a, from + used, bytes, to + made * a.channels, frames);
        made += frames;
        used += bytes;
    }
    wr32(ARG(5), made * 2 * a.channels);
    wr32(ARG(6), used);
    c->r[EAX] = 0;
    c->r[ESP] += 4;
}

#define E(name) {#name, api_##name}
const Api g_api_sound[] = {
    E(DirectSoundCreate), {"EAXDirectSoundCreate", api_DirectSoundCreate}, E(ds_QueryInterface), E(ds_AddRef), E(ds_Release), E(ds_CreateSoundBuffer), E(ds_GetCaps),
    E(ds_DuplicateSoundBuffer), E(ds_SetCooperativeLevel), E(ds_Compact), E(ds_GetSpeakerConfig), E(ds_SetSpeakerConfig), E(ds_Initialize),
    E(dsb_QueryInterface), E(dsb_AddRef), E(dsb_Release), E(dsb_GetCaps), E(dsb_GetCurrentPosition), E(dsb_GetFormat), E(dsb_GetVolume),
    E(dsb_GetPan), E(dsb_GetFrequency), E(dsb_GetStatus), E(dsb_Initialize), E(dsb_Lock), E(dsb_Play), E(dsb_SetCurrentPosition),
    E(dsb_SetFormat), E(dsb_SetVolume), E(dsb_SetPan), E(dsb_SetFrequency), E(dsb_Stop), E(dsb_Unlock), E(dsb_Restore),
    E(timeSetEvent), E(timeKillEvent), E(mmioOpenA), E(mmioClose), E(mmioSeek), E(mmioRead), E(mmioDescend), E(mmioAscend),
    {0, 0}
};

#ifdef MOVIES
void movie_sound_start(void) { start(); }
#endif
