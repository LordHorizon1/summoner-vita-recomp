/* What the player is pressing; filled by the host. */
#ifndef INPUT_H
#define INPUT_H
#include <stdint.h>

enum {
    PAD_CROSS = 1, PAD_CIRCLE = 2, PAD_SQUARE = 4, PAD_TRIANGLE = 8, PAD_L = 16, PAD_R = 32,
    PAD_UP = 64, PAD_DOWN = 128, PAD_LEFT = 256, PAD_RIGHT = 512, PAD_START = 1024, PAD_SELECT = 2048,
    PAD_L2 = 4096, PAD_R2 = 8192, PAD_L3 = 16384, PAD_R3 = 32768     /* rear touch pad taps */
};
typedef struct {
    uint32_t buttons;
    float lx, ly, rx, ry;       /* -1..1, down and right positive */
    int touch;                  /* front screen touched at tx, ty (game's 640x480) */
    float tx, ty;
} Pad;

void plat_pad(Pad *p);
extern unsigned g_frame;
int input_script(Pad *p, const char *path);       /* 1 if the file exists and has lines */
void input_cursor(int *x, int *y);
void input_set_cursor(int x, int y);
void texts_pump(void);      /* texts.c */
#endif
