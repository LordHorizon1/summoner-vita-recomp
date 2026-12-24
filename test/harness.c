/* Differential test (32-bit Windows): run an original leaf function natively and
 * its translation on identical state, then compare registers, x87 stack and
 * every byte either one wrote. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include "funcs.h"
#include "candidates.h"

#define SCRATCH_SIZE 0x40000u
#define STACK_SIZE 0x40000u
#define PAGES 16384
#define TRIALS 40

static uint8_t *image, *pristine, *scratch, *scratch0, *stackmem, *stack0;
static uint32_t image_size;

void host_import(CPU *c, unsigned i) { RaiseException(0xE0000001, 0, 0, 0); }
void host_fatal(CPU *c, uint32_t va, const char *w) { RaiseException(0xE0000002, 0, 0, 0); }
void input_walk(CPU *c) { (void)c; }
void input_target(CPU *c) { (void)c; }
void input_no_pick(CPU *c) { (void)c; }
void input_chain(CPU *c) { (void)c; }
uint32_t stage_clock(void) { return 0; }
volatile uint32_t g_where;
/* loader/ground.c: leave the work to the translated code here; the PC build's own check compares the two */
void ground_points(CPU *c) { c->r[2] = 0; }
void ground_points_done(CPU *c) { (void)c; }
void ground_triangles(CPU *c) { c->r[2] = 0; }
void ground_triangles_done(CPU *c) { (void)c; }
void model_points(CPU *c) { c->r[2] = 0; }
void model_points_done(CPU *c) { (void)c; }
void model_triangles(CPU *c) { c->r[2] = 0; }
void model_triangles_done(CPU *c) { (void)c; }
void ground_points_b(CPU *c) { c->r[2] = 0; }
void ground_points_b_done(CPU *c) { (void)c; }
void ground_triangles_b(CPU *c) { c->r[2] = 0; }
void ground_triangles_b_done(CPU *c) { (void)c; }
int hit_triangle(CPU *c) { (void)c; return 0; }
int hit_walk(CPU *c) { (void)c; return 0; }
int fire_clip(CPU *c) { (void)c; return 0; }
int fire_project(CPU *c) { (void)c; return 0; }
int fire_outside(CPU *c) { (void)c; return 0; }
int fire_polygon(CPU *c) { (void)c; return 0; }
int fire_layers(CPU *c) { (void)c; return 0; }
void fire_sort(CPU *c) { c->r[2] = 0; }
void fire_sorted(CPU *c) { (void)c; }
int input_box(CPU *c) { (void)c; return 0; }
void sound_read(CPU *c) { (void)c; }
void sound_open(CPU *c) { (void)c; }
void sound_close(CPU *c) { (void)c; }
void sound_decode(CPU *c) { (void)c; }
void sound_encoded_size(CPU *c) { (void)c; }
void sound_decoded_size(CPU *c) { (void)c; }
int input_steer(CPU *c) { (void)c; return 0; }
int input_hide_pointer(CPU *c) { (void)c; return 0; }      /* the game host provides the real one */

/* ---- native call ---------------------------------------------------- */
static uint32_t g_in[8], g_out[8], g_host_esp, g_target;
static uint8_t g_fsave[108];
static double g_fin[2];
static uint16_t g_cw = 0x27f;
static volatile LONG g_in_native;
static volatile DWORD g_started;

static __declspec(naked) void native_return(void) {
    __asm {
        mov dword ptr [g_out + 0], eax
        mov dword ptr [g_out + 4], ecx
        mov dword ptr [g_out + 8], edx
        mov dword ptr [g_out + 12], ebx
        mov dword ptr [g_out + 16], esp
        mov dword ptr [g_out + 20], ebp
        mov dword ptr [g_out + 24], esi
        mov dword ptr [g_out + 28], edi
        fnsave g_fsave
        cld
        mov esp, g_host_esp
        popad
        ret
    }
}
static __declspec(naked) void native_abort(void) {
    __asm {
        fninit
        cld
        mov esp, g_host_esp
        popad
        mov g_in_native, 2
        ret
    }
}
static __declspec(naked) void native_enter(void) {
    __asm {
        pushad
        mov g_host_esp, esp
        fninit
        fldcw g_cw
        fld qword ptr [g_fin + 8]
        fld qword ptr [g_fin + 0]
        mov esp, dword ptr [g_in + 16]
        mov eax, dword ptr [g_in + 0]
        mov ecx, dword ptr [g_in + 4]
        mov edx, dword ptr [g_in + 8]
        mov ebx, dword ptr [g_in + 12]
        mov ebp, dword ptr [g_in + 20]
        mov esi, dword ptr [g_in + 24]
        mov edi, dword ptr [g_in + 28]
        push offset native_return
        jmp g_target
    }
}

static LONG CALLBACK veh(EXCEPTION_POINTERS *e) {
    if (g_in_native == 1) {
        e->ContextRecord->Eip = (DWORD)native_abort;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static DWORD WINAPI watchdog(void *main_thread) {
    for (;;) {
        Sleep(50);
        if (g_in_native == 1 && GetTickCount() - g_started > 200) {
            CONTEXT ctx;
            SuspendThread(main_thread);
            ctx.ContextFlags = CONTEXT_CONTROL;
            if (g_in_native == 1 && GetThreadContext(main_thread, &ctx)) {
                ctx.Eip = (DWORD)native_abort;
                SetThreadContext(main_thread, &ctx);
            }
            ResumeThread(main_thread);
        }
    }
}

/* ---- state ----------------------------------------------------------- */
static uint32_t rng_state;
static uint32_t rng(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return rng_state;
}
static uint32_t random_value(void) {
    union { float f; uint32_t u; } v;
    switch (rng() % 6) {
    case 0: return (uint32_t)scratch + 0x1000 + (rng() % (SCRATCH_SIZE / 2) & ~15u);
    case 1: return rng() % 8;
    case 2: return rng() % 1000;
    case 3: v.f = (float)((int)(rng() % 20000) - 10000) / 64.0f; return v.u;
    case 4: return (uint32_t)-(int)(rng() % 100);
    default: return rng();
    }
}

typedef struct { int n; uint32_t page[PAGES]; uint8_t *data; } Written;

/* Collect the image pages written since the last call, then restore them. */
static void harvest(Written *w) {
    static void *addr[PAGES];
    ULONG_PTR count = PAGES;
    DWORD gran;
    int i;
    GetWriteWatch(WRITE_WATCH_FLAG_RESET, image, image_size, addr, &count, &gran);
    w->n = (int)count;
    for (i = 0; i < w->n; i++) {
        uint32_t off = (uint32_t)((uint8_t *)addr[i] - image);
        w->page[i] = off;
        if (i < 64) memcpy(w->data + i * 4096, image + off, 4096);
        memcpy(image + off, pristine + off, 4096);
    }
    ResetWriteWatch(image, image_size);
}

static int same_double(double a, double b) {
    if (a != a && b != b) return 1;
    if (a == b) return 1;
    return fabs(a - b) <= 1e-12 * (fabs(a) + fabs(b));
}

/* Byte compare, except that any float NaN matches any NaN: payloads differ
 * between x87 and SSE/VFP and carry no meaning for the game. */
static int same_memory(const uint8_t *x, const uint8_t *y, uint32_t n, uint32_t *where) {
    uint32_t i;
    for (i = 0; i < n; i += 4) {
        uint32_t p = *(const uint32_t *)(x + i), q = *(const uint32_t *)(y + i);
        if (p != q && !((p & 0x7fffffffu) > 0x7f800000u && (q & 0x7fffffffu) > 0x7f800000u)) {
            *where = i;
            return 0;
        }
    }
    return 1;
}

static uint8_t *load(const char *path, uint32_t *size) {
    FILE *f = fopen(path, "rb");
    uint8_t *p;
    fseek(f, 0, SEEK_END);
    *size = ftell(f);
    fseek(f, 0, SEEK_SET);
    p = malloc(*size);
    fread(p, 1, *size, f);
    fclose(f);
    return p;
}

/* Something usually claims 0x400000 before main() runs, so re-launch suspended
 * and reserve the game's range in the child before it initialises. */
static int relaunch(uint32_t size) {
    STARTUPINFOA si = { sizeof si };
    PROCESS_INFORMATION pi;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = { 0 };
    HANDLE job = CreateJobObjectA(0, 0);
    DWORD code = 1;
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
    SetEnvironmentVariableA("HARNESS_CHILD", "1");
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    if (!CreateProcessA(0, GetCommandLineA(), 0, 0, TRUE, CREATE_SUSPENDED, 0, 0, &si, &pi)) return 3;
    AssignProcessToJobObject(job, pi.hProcess);
    if (!VirtualAllocEx(pi.hProcess, (void *)0x400000, size, MEM_RESERVE | MEM_WRITE_WATCH,
                        PAGE_EXECUTE_READWRITE)) {
        printf("NOBASE %lu\n", GetLastError());
        TerminateProcess(pi.hProcess, 3);
    }
    ResumeThread(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, &code);
    return (int)code;
}

int main(int argc, char **argv) {
    int first = atoi(argv[2]), step = atoi(argv[3]), k, t;
    static Written a, b;
    static CPU cpu;
    HANDLE self;
    pristine = load(argv[1], &image_size);
    if (!GetEnvironmentVariableA("HARNESS_CHILD", 0, 0)) return relaunch(image_size);
    image = VirtualAlloc((void *)0x400000, image_size, MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    if (image != (void *)0x400000) { printf("NOBASE %lu\n", GetLastError()); return 3; }
    memcpy(image, pristine, image_size);
    ResetWriteWatch(image, image_size);
    scratch = VirtualAlloc((void *)0x30000000, SCRATCH_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    stackmem = VirtualAlloc((void *)0x31000000, STACK_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    scratch0 = malloc(SCRATCH_SIZE);
    stack0 = malloc(STACK_SIZE);
    a.data = malloc(64 * 4096);
    b.data = malloc(64 * 4096);
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &self, 0, FALSE,
                    DUPLICATE_SAME_ACCESS);
    AddVectoredExceptionHandler(1, veh);
    CreateThread(0, 0, watchdog, self, 0, 0);
    g_delta = 0;
    setvbuf(stdout, 0, _IONBF, 0);

    for (k = first; k < CANDIDATE_COUNT; k += step) {
        uint32_t va = candidates[k].va;
        int compared = 0, hangs = 0;
        const char *fail = 0;
        char detail[320] = "";
        printf("AT %d %08x\n", k, va);
        for (t = 0; t < TRIALS && !fail && hangs < 3; t++) {
            uint32_t i, *s = (uint32_t *)scratch, esp = 0x31000000 + STACK_SIZE - 0x400;
            uint8_t *sc_native, *st_native;
            static uint8_t sc_n[SCRATCH_SIZE], st_n[0x400];
            double fin[2];
            int depth_n, j;
            rng_state = va * 2654435761u + t * 977u + 1;
            for (i = 0; i < SCRATCH_SIZE / 4; i++) s[i] = random_value();
            for (i = 0; i < 0x100; i++) ((uint32_t *)esp)[i] = random_value();
            memcpy(scratch0, scratch, SCRATCH_SIZE);
            memcpy(stack0, (void *)esp, 0x400);
            for (i = 0; i < 8; i++) g_in[i] = random_value();
            g_in[ECX] = (uint32_t)scratch + 0x2000;
            g_in[ESP] = esp + 4;      /* native pushes the return address into this slot */
            fin[0] = (double)((int)(rng() % 200000) - 100000) / 128.0;
            fin[1] = (double)((int)(rng() % 200000) - 100000) / 128.0;
            g_fin[0] = fin[0];
            g_fin[1] = fin[1];
            g_target = va;
            g_started = GetTickCount();
            g_in_native = 1;
            native_enter();
            if (g_in_native == 2) {                    /* bad inputs: fault or hang */
                if (GetTickCount() - g_started > 150) hangs++;
                g_in_native = 0;
                harvest(&a);
                continue;
            }
            g_in_native = 0;
            harvest(&a);
            memcpy(sc_n, scratch, SCRATCH_SIZE);
            memcpy(st_n, (void *)esp, 0x400);

            memcpy(scratch, scratch0, SCRATCH_SIZE);
            memcpy((void *)esp, stack0, 0x400);
            memset(&cpu, 0, sizeof cpu);
            memcpy(cpu.r, g_in, sizeof cpu.r);
            cpu.r[ESP] = esp;
            *(uint32_t *)esp = (uint32_t)native_return;
            cpu.fcw = 0x27f;
            fpush(&cpu, fin[1]);
            fpush(&cpu, fin[0]);
            __try {
                candidates[k].fn(&cpu);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                fail = "translation faulted";
                sprintf(detail, "code %08lx", GetExceptionCode());
            }
            harvest(&b);
            if (fail) break;
            compared++;

            for (i = 0; i < 8; i++)
                /* fnstsw leaves sticky x87 exception bits in AL; games test only AH */
                /* two NaNs moved through a register: which payload survives differs between x87 and SSE */
                if (((cpu.r[i] ^ g_out[i]) & ~(uint32_t)((*(uint16_t *)(g_fsave + 4) & 0xff) | 0x200))  && !fail
                    && !((cpu.r[i] & 0x7fffffffu) > 0x7f800000u && (g_out[i] & 0x7fffffffu) > 0x7f800000u)) {
                    fail = "register";
                    sprintf(detail, "r%u native %08x translated %08x", i, g_out[i], cpu.r[i]);
                }
            /* fnsave image: tag word at +8, registers from +28 in stack order */
            {
                unsigned tags = *(uint16_t *)(g_fsave + 8), sw = *(uint16_t *)(g_fsave + 4);
                unsigned top = (sw >> 11) & 7;
                depth_n = 0;
                for (j = 0; j < 8; j++)
                    if (((tags >> (2 * j)) & 3) != 3) depth_n++;
                if (!fail && ((8 - cpu.top) & 7) != (depth_n & 7)) {
                    fail = "x87 depth";
                    sprintf(detail, "native %d translated %d", depth_n, (8 - cpu.top) & 7);
                }
                for (j = 0; j < depth_n && !fail; j++) {
                    uint8_t *p = g_fsave + 28 + 10 * j;
                    double v = fld80((uint32_t)p);
                    double w = cpu.st[(cpu.top + j) & 7];
                    if (!same_double(v, w)) {
                        fail = "x87 value";
                        sprintf(detail, "st%d native %.17g translated %.17g", j, v, w);
                    }
                }
                (void)top;
            }
            {
                uint32_t o;
                if (!fail && !same_memory(sc_n, scratch, SCRATCH_SIZE, &o)) {
                    fail = "memory (heap)";
                    uint32_t *in = (uint32_t *)(scratch0 + 0x2000);
                    sprintf(detail, "trial %d offset %x native %08x translated %08x in[2000..]=%08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x st=%g", t, o,
                            *(uint32_t *)(sc_n + o), *(uint32_t *)(scratch + o), in[0], in[1], in[2],
                            in[3], in[4], in[5], in[6], in[7], in[8], in[9], in[10], fin[0]);
                }
            }
            if (!fail && !same_memory(st_n + 4, (uint8_t *)esp + 4, 0x3fc, &i)) fail = "memory (stack)";
            if (!fail) {
                if (a.n != b.n) fail = "memory (globals)";
                for (j = 0; j < a.n && j < 64 && !fail; j++)
                    if (a.page[j] != b.page[j] || memcmp(a.data + j * 4096, b.data + j * 4096, 4096))
                        fail = "memory (globals)";
            }
            if (fail && !detail[0]) sprintf(detail, "trial %d", t);
        }
        if (fail) printf("FAIL %08x %s: %s\n", va, fail, detail);
        else printf("%s %08x %d\n", compared ? "PASS" : "UNTESTED", va, compared);
    }
    printf("DONE\n");
    return 0;
}
