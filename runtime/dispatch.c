/* Indirect calls: guest address -> translated C function or host import. */
#include "cpu.h"

#define IMPORT_BASE 0xF0000000u

extern const uint32_t g_func_addr[];
extern const GuestFn g_func_ptr[];
extern const unsigned g_func_count;

/* supplied by the platform layer */
void host_import(CPU *c, unsigned index);
void host_fatal(CPU *c, uint32_t va, const char *what);

/* function number + 1 for every code address: the game makes thousands of these calls a frame */
#define TEXT_LOW 0x401000u
#define TEXT_SIZE 0x180000u
static uint16_t func_index[TEXT_SIZE];
static int index_ready;

void dispatch(CPU *c, uint32_t target) {
    unsigned lo = 0, hi = g_func_count;
    if (target >= IMPORT_BASE) {
        host_import(c, (target - IMPORT_BASE) / 4);
        return;
    }
    if (target - TEXT_LOW < TEXT_SIZE) {
        if (!index_ready) {
            for (; lo < hi; lo++)
                if (g_func_addr[lo] - TEXT_LOW < TEXT_SIZE) func_index[g_func_addr[lo] - TEXT_LOW] = (uint16_t)(lo + 1);
            index_ready = 1;
        }
        lo = func_index[target - TEXT_LOW];
        if (lo) {
            g_func_ptr[lo - 1](c);
            return;
        }
    }
    host_fatal(c, target, "indirect call to an address with no translated function");
}

void x86_trap(CPU *c, uint32_t va, const char *what) { host_fatal(c, va, what); }

/* constructors that only return "this" */
int x86_empty_ctor(uint32_t t) { return t == 0x505530u || t == 0x5081C0u || t == 0x544B70u || t == 0x50F590u; }
