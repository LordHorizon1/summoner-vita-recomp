/* Vita controls, following the PS2 version's layout, turned into what the PC
 * game understands: window messages for keys and mouse buttons, a cursor
 * position, and the game's own "walk toward this point" command. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "guest.h"
#include "input.h"
#include "movie.h"

/* game variables */
#define G_SCREEN 0x5bd814u          /* which screen is up */
#define SCREEN_PLAY 0u
#define G_TUTORIAL 0x5f966cu        /* the tutorial whose pages are showing, or 0 */
#define G_FLAGS 0x5fbfd8u           /* bit 0x20: a cutscene is playing */
#define G_SCENE 0x601e68u           /* the cutscene */
#define G_PLAYER 0x5fcc88u          /* the character being controlled */
#define G_AIMING 0x58bdb8u          /* -1, or what a chosen spell or item is waiting to be aimed at */
#define G_BEINGS 0x970770u          /* ring of characters, dropped items...: next at +4 */
#define G_USABLES 0x248ce40u        /* #Clicks of the level (boxes, barrels, graves): count at 0x2491a68, 0x10c bytes each:
                                     * object, what is in it, +0x104 bit 0 emptied, +0x108 how many */
#define G_OBJECT_COUNT 0xa5a2c8u    /* everything standing in the level, 0x70 bytes each: name, +8 flags, 0x100 = door, +0x14 place */
#define G_OBJECTS 0xa5a2ccu
#define G_USABLE_COUNT 0x2491a68u
/* kinds of character (+0xC): 4 people, 5 and 9 creatures, 7 companions; 6 and 8 cannot be clicked */
#define IS_CREATURE(t) ((t) == 5 || (t) == 9)
#define G_MAY_WALK 0x60aba0u        /* 0 after a click on something, until the next click: holding the button does not walk */

/* keyboard scan codes; +0x80 marks the extended keys */
enum {
    K_ESC = 0x01, K_TAB = 0x0F, K_ENTER = 0x1C, K_I = 0x17, K_CTRL = 0x1D, K_S = 0x1F, K_H = 0x23, K_SHIFT = 0x2A,
    K_C = 0x2E, K_M = 0x32, K_ALT = 0x38, K_SPACE = 0x39, K_CAPS = 0x3A, K_F12 = 0x58,
    K_UP = 0xC8, K_LEFT = 0xCB, K_RIGHT = 0xCD, K_DOWN = 0xD0
};

static float cursor_x = 320, cursor_y = 240;
static uint8_t key_down[256], want_key[256];
static int mouse_down[2], want_mouse[2];
static int walking;
static float walk_x, walk_y, walk_speed;        /* stick direction and strength */
static float face_x, face_z = 1;                /* where the character last walked to */
static int by_buttons = 1;                      /* last used the buttons, not the screen: no pointer in play */
static int aiming;
static int chain_open;          /* frames left in which the chain symbol counts as showing */
static Pad pad;
static uint32_t stale;         /* buttons still held from the previous screen */

uint32_t guest_message(CPU *c, uint32_t msg, uint32_t wparam, uint32_t lparam);     /* user32.c */

void input_cursor(int *x, int *y) { *x = (int)cursor_x; *y = (int)cursor_y; }
void input_set_cursor(int x, int y) { cursor_x = (float)x; cursor_y = (float)y; }

static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
/* stop short of the screen edges in play: there the game turns the camera */
static void place_cursor(float x, float y, float margin) {
    cursor_x = clampf(x, margin, 639 - margin);
    cursor_y = clampf(y, margin, 479 - margin);
}

/* dead zone, then full range */
static void stick(float *x, float *y) {
    float n = sqrtf(*x * *x + *y * *y), k;
    if (n < 0.22f) { *x = *y = 0; return; }
    k = (n > 1 ? 1 : (n - 0.22f) / 0.78f) / n;
    *x *= k;
    *y *= k;
}

static void send_changes(CPU *c) {
    static const uint32_t messages[2][2] = {{0x202, 0x201}, {0x205, 0x204}};
    uint32_t at = (uint32_t)(int)cursor_x | (uint32_t)(int)cursor_y << 16;
    int i;
    for (i = 0; i < 256; i++) {
        if (want_key[i] == key_down[i]) continue;
        key_down[i] = want_key[i];
        guest_message(c, want_key[i] ? 0x100 : 0x101, 0,
                      1u | (uint32_t)(i & 0x7F) << 16 | (i & 0x80 ? 1u << 24 : 0) | (want_key[i] ? 0 : 0xC0000000u));
    }
    for (i = 0; i < 2; i++) {
        if (want_mouse[i] == mouse_down[i]) continue;
        mouse_down[i] = want_mouse[i];
        guest_message(c, messages[i][want_mouse[i]], 0, at);
    }
}

static int held(uint32_t b) { return (pad.buttons & b) != 0; }

/* Scripted presses for testing: lines of "first_frame last_frame control [x y]", where control is
 * a button name, lstick, rstick or touch */
unsigned g_frame;       /* frames shown so far */
static int test_travel, test_screen = -1, test_tutorial = -1, test_goto, test_cast = -1, test_cast_kind;     /* cast 9 0: aim spell 9 at somebody, cast 9 1: at a place; goto 0: walk to the nearest box with something in it, 1: to a door */
static int test_hunt;   /* script control "hunt": go to the nearest enemy; "chain": also fight it */
int input_script(Pad *p, const char *path) {
    test_hunt = test_travel = test_goto = 0;
    test_screen = test_tutorial = -1;
    static const char *const names[] = {"cross", "circle", "square", "triangle", "l", "r", "up", "down", "left",
                                        "right", "start", "select", "l2", "r2", "l3", "r3"};
    static struct { unsigned from, to; int kind; float x, y; } s[256];
    static int n = -1;
    int i, k;
    if (n < 0) {
        char line[128], name[32];
        FILE *f = fopen(path, "r");
        for (n = 0; f && n < 256 && fgets(line, sizeof line, f);) {
            s[n].x = s[n].y = 0;
            if (sscanf(line, "%u %u %31s %f %f", &s[n].from, &s[n].to, name, &s[n].x, &s[n].y) < 3) continue;
            s[n].kind = !strcmp(name, "lstick") ? 100 : !strcmp(name, "rstick") ? 101 : !strcmp(name, "touch") ? 102 : !strcmp(name, "hunt") ? 103 : !strcmp(name, "chain") ? 104 : !strcmp(name, "travel") ? 105 : !strcmp(name, "screen") ? 106 : !strcmp(name, "tutorial") ? 107 : !strcmp(name, "goto") ? 108 : !strcmp(name, "cast") ? 109 : -1;
            for (k = 0; k < 16; k++) if (!strcmp(name, names[k])) s[n].kind = k;
            if (s[n].kind < 0) { printf("unknown control %s\n", name); continue; }
            n++;
        }
        if (f) fclose(f);
    }
    for (i = 0; i < n; i++) {
        if (g_frame < s[i].from || g_frame > s[i].to) continue;
        if (s[i].kind < 16) p->buttons |= 1u << s[i].kind;
        else if (s[i].kind == 100) p->lx = s[i].x, p->ly = s[i].y;
        else if (s[i].kind == 101) p->rx = s[i].x, p->ry = s[i].y;
        else if (s[i].kind == 103) test_hunt = 1;
        else if (s[i].kind == 104) test_hunt = 2;
        else if (s[i].kind == 105) test_travel = 1;
        else if (s[i].kind == 106) test_screen = (int)s[i].x;
        else if (s[i].kind == 107) test_tutorial = (int)s[i].x;
        else if (s[i].kind == 108) test_goto = 1 + (int)s[i].x;
        else if (s[i].kind == 109) test_cast = (int)s[i].x, test_cast_kind = (int)s[i].y;
        else p->touch = 1, p->tx = s[i].x, p->ty = s[i].y;
    }
    return n > 0;
}

uint32_t guest_call(CPU *c, uint32_t fn, int n, const uint32_t *args);     /* user32.c */

/* Conversations (0x409000): up and down step through the replies by putting the pointer on
 * them, so X says the highlighted one. Returns 0 when there is nothing to step through. */
#define SCREEN_TALK 13u
#define SCREEN_TITLE 14u
#define T_STATE 0x5bc48cu           /* 1: reading, 3: replies shown */
#define T_LIST 0x2545b68u           /* the list: x +4, y +8, scroll target +0x10, width +0x14, count +0x24 */
#define T_LINES 0x2545b80u          /* 0x18 bytes a reply: offset +0, height +0x20 */
static int step_replies(CPU *c) {
    static uint32_t chosen;
    static int was;
    uint32_t state = rd32(T_STATE), n = rd32(T_LIST + 0x24), y;
    float x = (float)(int)rd32(T_LIST + 4), top = (float)(int)rd32(T_LIST + 8);
    int way = held(PAD_UP) || pad.ly < -0.5f ? -1 : held(PAD_DOWN) || pad.ly > 0.5f ? 1 : 0;
    CPU at = *c;
    if (state != 3 || !n || n > 64) {
        chosen = 0;
        was = way;
        if (state == 1) place_cursor(x + 6, top + 5, 1);     /* on "more" */
        return state == 1;
    }
    if (way != was && way < 0 && chosen) chosen--;
    if (way != was && way > 0) chosen++;
    was = way;
    if (chosen >= n) chosen = n - 1;
    c->r[ECX] = T_LIST;
    if (!(guest_call(c, 0x4D78B0u, 1, &chosen) & 0xff))                 /* out of sight: scroll to it */
        wr32(T_LIST + 0x10, 0u - rd32(T_LINES + 0x18 * chosen));
    y = guest_call(c, 0x4D7900u, 1, &chosen);
    *c = at;
    place_cursor(x + 12, top + (float)(int)y + (float)(int)rd32(T_LINES + 0x20 + 0x18 * chosen) * 0.5f, 1);
    return 1;
}

/* Question boxes (0x413e40: "travel to ...?", overwrite a saved game...) come up over any screen, with the
 * answers side by side. Stick or D-pad steps through them by putting the pointer on one, X says it.
 * Returns the number of answers, 0 when no such box is up. */
#define Q_X 0x5bd494u
#define Q_Y 0x5bd498u
#define Q_COUNT 0x5bd49cu
#define Q_STATE 0x5bd504u           /* bit 31: a box is up */
#define G_LAYOUT 0x60ad68u          /* index into the box measurements, by screen size */
static int question_was, question_chosen;
static uint32_t question_count(void) {
    uint32_t n = rd32(Q_COUNT);
    return (rd32(Q_STATE) & 0x80000000u) && n >= 1 && n <= 3 ? n : 0;
}
/* boxes with two answers have the harmless one, "no" or "cancel", last */
static int circle_is_no(int n) { return n == 2; }
static int stick_way(void) {
    if (held(PAD_LEFT | PAD_UP) || pad.lx < -0.5f || pad.ly < -0.5f) return -1;
    return held(PAD_RIGHT | PAD_DOWN) || pad.lx > 0.5f || pad.ly > 0.5f;
}
static void step_answers(CPU *c, int n) {
    int way = stick_way();
    uint32_t m = rd32(G_LAYOUT) * 8, all = 0xffffffffu, h;
    CPU at = *c;
    if (way != question_was) question_chosen += way;
    question_was = way;
    if (circle_is_no(n) && held(PAD_CIRCLE)) question_chosen = n - 1;      /* Circle: no */
    question_chosen = question_chosen < 0 ? 0 : question_chosen >= n ? n - 1 : question_chosen;
    h = guest_call(c, 0x508300u, 1, &all);                              /* height of a line of text */
    *c = at;
    place_cursor((float)(int)rd32(Q_X) + (float)(int)rd32(0x57ef88u + m) * (float)(question_chosen + 1) / (float)(n + 1),
                 (float)(int)(rd32(Q_Y) + rd32(0x57efd4u + m) + rd32(0x57efbcu + m)) - (float)(int)h * 0.5f, 1);
}


/* ---- menus ------------------------------------------------------------
 * Every menu asks one small function of the game, "is the pointer in this box?" (0x413460), for each of its
 * buttons and list lines. Running the menu's own input function with that question answered by us tells us
 * where everything is that can be pressed; the stick and D-pad then step from one to the next. */
#define MAX_BOXES 192
typedef struct { int x, y, w, h; } Box;
static Box boxes[MAX_BOXES], big[MAX_BOXES];
static int n_boxes, n_big, scanning;
static Box inside_of;           /* the box the pointer is said to be in during a scan */
static uint32_t scanned;        /* the screen that was looked at */
/* the small lists that open over a menu ("use, drop...", which direction an attack belongs to...) */
#define P_X 0x5bd71cu
#define P_Y 0x5bd720u
#define P_W 0x5bd724u
#define P_H 0x5bd728u
static int popup_up(void) { return (rd32(0x5bd77cu) & 0x80000000u) != 0; }
static const uint32_t menu_input[23] = {0, 0x4158f0, 0x42ba50, 0x402680, 0x4209b0, 0x42a190, 0x427e10, 0x4051e0, 0x425c90, 0x4217c0,
    0x41af30, 0x423220, 0x41fb00, 0, 0x41d910, 0x40a880, 0x4069e0, 0x409cd0, 0x41c2a0, 0x419560, 0x4017f0, 0, 0};

static int same_box(const Box *a, const Box *b) { return a->x == b->x && a->y == b->y && a->w == b->w && a->h == b->h; }
int input_box(CPU *c) {
    Box b;
    int i, hit;
    if (!scanning) return 0;
    if (scanning == 2) {                /* tests: which of the game's questions are ever asked */
        static uint32_t seen[128];
        uint32_t at = rd32(c->r[ESP]);
        for (i = 0; i < 128 && seen[i] && seen[i] != at; i++) {}
        if (i < 128 && !seen[i]) { seen[i] = at; plat_log("  asked from %x on screen %u", at, scanned); }
    }
    b.x = (int)ARG(2); b.y = (int)ARG(3); b.w = (int)ARG(4); b.h = (int)ARG(5);
    hit = same_box(&b, &inside_of);
    for (i = 0; i < n_boxes && !same_box(&boxes[i], &b); i++) {}
    if (i == n_boxes && n_boxes < MAX_BOXES && b.w > 3 && b.h > 3 && !(b.w == 16 && b.h == 22) /* list arrows: the list moves by itself */ && b.x >= -4 && b.y >= -4 && b.x + b.w <= 700 && b.y + b.h <= 500) boxes[n_boxes++] = b;
    c->r[EAX] = (uint32_t)hit;
    c->r[ESP] += 4;
    return 1;
}
static int holds(const Box *a, const Box *b) {      /* the middle of b lies in a */
    int x = b->x + b->w / 2, y = b->y + b->h / 2;
    return !same_box(a, b) && x >= a->x && x < a->x + a->w && y >= a->y && y < a->y + a->h && a->w * a->h > b->w * b->h;
}
/* The character page (0x42bb00): a skill that can be raised has a small plus and minus on its line. The game looks
 * for them only at the moment of a press, so they are worked out here the way it does. */
#define SCREEN_CHARACTER 2u
#define SKILL_ROWS 0x5f90d8u        /* 20 bytes a line: byte 0 = a chain attack, not a skill */
#define SKILL_TOP 0x5f93a8u         /* first line shown */
#define SKILL_COUNT 0x5f939cu
static int skill_line(int x, int y, int line) {     /* the line at a place, -1: none */
    uint32_t m = rd32(G_LAYOUT);
    int x0 = (int)rd32(0x580cf8u + 8 * m), y0 = (int)rd32(0x580cfcu + 8 * m), w = (int)rd32(0x5928e8u + 4 * m), k;
    if (line < 1 || x < x0 || x >= x0 + w || y < y0) return -1;
    k = (y - y0) / line;
    if (k >= (int)rd32(0x5928f4u + 4 * m) || k + (int)rd32(SKILL_TOP) >= (int)rd32(SKILL_COUNT)) return -1;
    return k;
}
static void add_signs(CPU *c, int line) {
    uint32_t m = rd32(G_LAYOUT);
    int n = n_boxes, i, k = 0, half = ((int)rd32(0x5f95f4u) + 1) / 2, high = (int)rd32(0x5f95f8u);
    int x = (int)(rd32(0x592918u + 8 * m) + rd32(0x580cf8u + 8 * m)), y = (int)(rd32(0x59291cu + 8 * m) + rd32(0x580cfcu + 8 * m));
    static Box old[MAX_BOXES];
    memcpy(old, boxes, sizeof old);
    for (i = 0; i < n; i++) {
        int row = old[i].w >= 100 && old[i].h == line ? skill_line(old[i].x + 5, old[i].y + line / 2, line) : -1;
        uint32_t which = (uint32_t)row + rd32(SKILL_TOP);
        if (row >= 0 && k + 2 < MAX_BOXES && (guest_call(c, 0x42BFC0u, 1, &which) & 0xff)) {
            Box plus = {x, y + row * line, half, high}, minus = {x + half, y + row * line, half, high};
            boxes[k++] = plus;
            boxes[k++] = minus;
        } else if (k < MAX_BOXES) boxes[k++] = old[i];
    }
    n_boxes = k;
}

static void scan(CPU *c, uint32_t screen) {
    CPU at = *c;
    uint32_t none = 0, all = 0xffffffffu, line;
    uint8_t mouse = rd8(0x257f021u);
    int i, k, n;
    static uint8_t frame[MAX_BOXES];
    n_boxes = n_big = 0;
    scanned = screen;
    if (screen > 22 || !menu_input[screen]) return;
    wr8(0x257f021u, 0);         /* no mouse button is down, whatever the player holds */
    scanning = getenv("SUMMONER_BOXES") ? 2 : 1;
    memset(&inside_of, 0, sizeof inside_of);
    guest_call(c, menu_input[screen], 1, &none);
    n = n_boxes;
    line = guest_call(c, 0x508300u, 1, &all);
    if (line < 6 || line > 40) line = 14;
    for (i = 0; i < n; i++)     /* lists look at their lines only when the pointer is in the list */
        if (boxes[i].w >= 100 && boxes[i].h >= (int)line * 2) big[n_big++] = boxes[i];
    for (k = 0; k < n_big && k < 12; k++) {
        inside_of = big[k];
        guest_call(c, menu_input[screen], 1, &none);
    }
    scanning = 0;
    wr8(0x257f021u, mouse);
    *c = at;
    if (popup_up()) {           /* nothing else answers while a small list is open */
        int x = (int)rd32(P_X), y = (int)rd32(P_Y), w = (int)rd32(P_W), h = (int)rd32(P_H);
        for (i = k = 0; i < n_boxes; i++) {
            const Box *b = &boxes[i];
            if (b->x >= x - 2 && b->x + b->w <= x + w + 2 && b->y >= y - 2 && b->y + b->h <= y + h + 4 && b->h <= (int)line + 2) boxes[k++] = *b;
        }
        if (k) n_boxes = k;
    }
    /* what contains others is a frame, not something to press */
    for (i = 0; i < n_boxes; i++) {
        for (k = 0; k < n_boxes && !holds(&boxes[i], &boxes[k]); k++) {}
        frame[i] = k < n_boxes;
    }
    for (i = k = 0; i < n_boxes; i++) if (!frame[i]) boxes[k++] = boxes[i];
    n_boxes = k;
    if (screen == SCREEN_CHARACTER && !popup_up()) add_signs(c, (int)line), *c = at;
}

static const Box *box_at(const Box *list, int n, int x, int y) {
    int i;
    for (i = 0; i < n; i++)
        if (x >= list[i].x && x < list[i].x + list[i].w && y >= list[i].y && y < list[i].y + list[i].h) return &list[i];
    return 0;
}
static int apart(int a, int an, int b, int bn) {       /* distance between two stretches, 0 if they touch */
    return a + an <= b ? b - a - an : b + bn <= a ? a - b - bn : 0;
}
static void point_at(const Box *b) {
    /* wide lines: near the end, so that the pointer does not cover the text */
    place_cursor((float)(b->w > 120 ? b->x + b->w - 24 : b->x + b->w / 2), (float)(b->y + b->h / 2), 1);
}
static const Box *next_box(int dx, int dy) {
    int x = (int)cursor_x, y = (int)cursor_y, i;
    const Box *from = box_at(boxes, n_boxes, x, y), *best = 0;
    float best_score = 1e9f;
    Box here = {x, y, 1, 1};
    if (from) here = *from;
    for (i = 0; i < n_boxes; i++) {
        const Box *b = &boxes[i];
        int mx = 2 * b->x + b->w - 2 * here.x - here.w, my = 2 * b->y + b->h - 2 * here.y - here.h;    /* doubled */
        float along, aside, score;
        if (b == from || (dx ? mx * dx : my * dy) <= 4) continue;
        along = (float)(dx ? apart(here.x, here.w, b->x, b->w) : apart(here.y, here.h, b->y, b->h));
        aside = (float)(dx ? apart(here.y, here.h, b->y, b->h) : apart(here.x, here.w, b->x, b->w));
        score = along + 3 * aside + 0.1f * (float)abs(dx ? my : mx) + 0.02f * (float)abs(dx ? mx : my);
        if (score < best_score) best_score = score, best = b;
    }
    return best;
}

/* the list a line belongs to */
static const Box *in_list(const Box *b) {
    if (scanned == SCREEN_CHARACTER && b->w < 30) return box_at(big, n_big, b->x + b->w / 2, b->y + b->h / 2);     /* plus and minus */
    const Box *list = b->w >= 100 && b->h < 40 ? box_at(big, n_big, b->x + b->w / 2, b->y + b->h / 2) : 0;
    return list && list->h > b->h ? list : 0;      /* a large button is not a list with itself in it */
}

#define SCREEN_MAP 3u
#define SCREEN_SPELLS 5u
#define SCREEN_SKILLS 6u
#define SCREEN_SAVES 8u
#define SCREEN_PAUSE 9u
#define G_WHEEL 0x257ef88u          /* mouse wheel, counted up and down */
static int at_last_save(void) {
    return (int)rd32(0x5c5b9cu) + (int)rd32(0x580628u + 4 * rd32(G_LAYOUT)) >= (int)rd32(0x5c596cu);
}
/* Returns 0 for a screen without anything to step through. */
static int step_menu(CPU *c, uint32_t screen, int fresh) {
    static int was_x, was_y, wait, quiet;
    int dx = held(PAD_RIGHT) - held(PAD_LEFT), dy = held(PAD_DOWN) - held(PAD_UP);
    const Box *to;
    if (screen != SCREEN_MAP && !dx && !dy) {
        if (fabsf(pad.lx) > 0.5f && fabsf(pad.lx) > fabsf(pad.ly)) dx = pad.lx > 0 ? 1 : -1;
        else if (fabsf(pad.ly) > 0.5f) dy = pad.ly > 0 ? 1 : -1;
    }
    if (dx) dy = 0;
    quiet = held(PAD_CROSS | PAD_SQUARE) || mouse_down[0] || mouse_down[1] ? 0 : quiet + 1;
    if (fresh) {
        int i;
        scan(c, screen);
        was_x = dx; was_y = dy; wait = 12;
        for (i = 0, to = 0; i < n_boxes; i++) {
            const Box *b = &boxes[i];
            int row = in_list(b) != 0, best = to && in_list(to) != 0;
            if (screen == SCREEN_PAUSE) { if (i == 2) to = b; continue; }       /* "save" */
            if (screen == SCREEN_SPELLS || screen == SCREEN_SKILLS) {      /* first line of the list, else the kinds above it */
                if (b->y > 160 ? b->w == 32 : b->w != 40) continue;
                if (!to || (b->y > 160 && to->y < 160)) to = b;
                continue;
            }
            if (b->y < 75 && b->w < 30) continue;          /* page, character and close buttons */
            if (!to || (row && !best) || (row == best && b->y < to->y)) to = b;
        }
        if (to) point_at(to);
        return n_boxes > 0;
    }
    if (!dx && !dy) { was_x = was_y = 0; return n_boxes > 0; }
    if (dx == was_x && dy == was_y && --wait > 0) return n_boxes > 0;
    wait = dx == was_x && dy == was_y ? 4 : 12;
    was_x = dx; was_y = dy;
    if (quiet > 2) scan(c, screen);             /* with a button held the menu must not be disturbed */
    to = next_box(dx, dy);
    if (dy) {
        /* at the end of a full list: move the list instead */
        const Box *at = box_at(boxes, n_boxes, (int)cursor_x, (int)cursor_y), *list = 0;
        if (at) list = in_list(at);
        if (list && !(to && to->x == at->x && to->w == at->w) &&
            (dy > 0 ? at->y + 2 * at->h > list->y + list->h : at->y - at->h < list->y)) {
            if (screen == SCREEN_SAVES && dy > 0 && at_last_save()) {
                Box del = {(int)rd32(0x5c5b40u), (int)rd32(0x5c5b44u), (int)rd32(0x5c5b48u), (int)rd32(0x5c5b4cu)};
                if (!(rd32(0x5c5b38u) & 4)) point_at(&del);     /* below the last line: the Delete button */
                return 1;
            }
            wr32(G_WHEEL, rd32(G_WHEEL) - (uint32_t)(dy * 120));
            return 1;
        }
    }
    if (to) point_at(to);
    if (getenv("SUMMONER_BOXES")) plat_log("  pointer at %d %d", (int)cursor_x, (int)cursor_y);
    return n_boxes > 0;
}

/* Chain attacks on the character page: X opens the list of directions, a right click in the PC game. */
static void x_on_chains(CPU *c) {
    static int was, swap;
    int down = held(PAD_CROSS);
    if (down && !was) {
        uint32_t all = 0xffffffffu;
        CPU at = *c;
        int row = skill_line((int)cursor_x, (int)cursor_y, (int)guest_call(c, 0x508300u, 1, &all));
        *c = at;
        swap = !popup_up() && row >= 0 && rd8(SKILL_ROWS + 20 * ((uint32_t)row + rd32(SKILL_TOP)));
    }
    if (!down && !was) swap = 0;
    was = down;
    if (swap) want_mouse[0] = 0, want_mouse[1] = down;
}

/* a small list has come up: onto its first line, and back to where the pointer was when it goes */
static void on_popup(CPU *c, uint32_t screen) {
    static int up;
    static float back_x, back_y;
    int i;
    const Box *first = 0;
    if (!popup_up()) {
        if (up > 3) place_cursor(back_x, back_y, 1);
        up = 0;
        return;
    }
    if (mouse_down[0] || mouse_down[1]) return;
    if (up < 4 && ++up == 3) {
        back_x = cursor_x; back_y = cursor_y;
        scan(c, screen);
        for (i = 0; i < n_boxes; i++) if (!first || boxes[i].y < first->y) first = &boxes[i];
        if (first) point_at(first);
    }
}

/* Volume, camera speed and brightness: left and right on the handle of a slider take hold of it and move it. */
#define SCREEN_OPTIONS 12u
static int is_handle(const Box *b) { return b->w == 13 && b->h == 28; }
static int step_slider(CPU *c) {
    static int on, after, y;
    int dx = held(PAD_RIGHT) - held(PAD_LEFT);
    if (!dx && fabsf(pad.lx) > 0.5f && fabsf(pad.lx) > fabsf(pad.ly)) dx = pad.lx > 0 ? 1 : -1;
    if (after) {                                /* let go: the handle has moved, stay on it */
        const Box *near_ = 0;
        int i;
        if (--after) return 1;
        scan(c, SCREEN_OPTIONS);
        for (i = 0; i < n_boxes; i++)
            if (is_handle(&boxes[i]) && abs(boxes[i].y + 14 - y) < 14 &&
                (!near_ || fabsf(boxes[i].x + 6 - cursor_x) < fabsf(near_->x + 6 - cursor_x))) near_ = &boxes[i];
        if (near_) point_at(near_);
        return 1;
    }
    if (!on) {
        const Box *b = box_at(boxes, n_boxes, (int)cursor_x, (int)cursor_y);
        if (!dx || !b || !is_handle(b) || held(PAD_CROSS)) return 0;
        y = b->y + 14;
        on = 1;
    } else if (!dx) { on = 0; after = 4; want_mouse[0] = 0; return 1; }
    want_mouse[0] = 1;
    if (++on > 3) place_cursor(cursor_x + (float)dx * 1.5f, cursor_y, 1);
    return 1;
}

/* Items: X opens what can be done with one (use, wear, look at...), a right click in the PC game. Square is then
 * the left button, which picks an item up while it is held. */
#define SCREEN_ITEMS 1u
static void x_on_items(CPU *c, uint32_t screen) {
    static int was, swap, opened;
    int down = held(PAD_CROSS | PAD_SQUARE);
    if (opened && !--opened) {                  /* onto the first line of what has just come up */
        const Box *b;
        scan(c, screen);
        b = next_box(0, 1);
        if (b && b->w < 150 && b->h < 20 && b->y < cursor_y + 20 && b->x < cursor_x + 20 && b->x + b->w > cursor_x - 20) point_at(b);
    }
    if (down && !was) {
        const Box *b;
        scan(c, screen);
        b = box_at(boxes, n_boxes, (int)cursor_x, (int)cursor_y);
        swap = b && ((b->w > 200 && b->h < 40) || (b->x + b->w < 325 && b->y > 80 && b->w > 30));
    }
    if (!down && was && swap) opened = 4;
    if (!down && !was) swap = 0;
    was = down;
    if (!swap) return;
    want_mouse[0] = held(PAD_SQUARE);
    want_mouse[1] = held(PAD_CROSS);
}

/* Trading: X on an item goes on to "buy" (or "sell"), X there does it, Circle goes back to the list. Square
 * changes between buying and selling. */
#define SCREEN_SHOP 7u
static void step_shop(CPU *c) {
    static int was, on_line, wait, tap, back_held;
    static float line_x, line_y;
    static int on_button;
    int x = held(PAD_CROSS), i;
    const Box *b;
    if (tap) {                                  /* pressing the arrow beside "buy" for the player */
        want_mouse[0] = tap > 3 && tap < 7;
        if (!--tap) {
            scan(c, SCREEN_SHOP);
            for (i = 0; i < n_boxes; i++) if (in_list(&boxes[i])) { point_at(&boxes[i]); break; }
        }
        return;
    }
    if (x && !was) {
        b = box_at(boxes, n_boxes, (int)cursor_x, (int)cursor_y);
        on_line = b && b->w >= 200;
        if (on_line) line_x = cursor_x, line_y = cursor_y;
    }
    if (!x && was && on_line) wait = 4;
    was = x;
    if (wait && !--wait) {
        scan(c, SCREEN_SHOP);
        for (i = 0, b = 0; i < n_boxes; i++)
            if (boxes[i].w > 40 && boxes[i].w < 90 && boxes[i].y > 300 && (!b || boxes[i].x < b->x)) b = &boxes[i];
        if (b) { point_at(b); on_button = 1; }
    }
    b = box_at(boxes, n_boxes, (int)cursor_x, (int)cursor_y);
    if (!b || b->w <= 40 || b->w >= 90) on_button = 0;
    if (held(PAD_CIRCLE) && on_button) { on_button = 0; back_held = 1; place_cursor(line_x, line_y, 1); }
    if (!held(PAD_CIRCLE)) back_held = 0;
    if (back_held) want_key[K_ESC] = 0;
    want_mouse[1] = 0;
    if (held(PAD_SQUARE)) {
        static const Box title = {300, 55, 60, 25};
        if (!back_held)
            for (i = 0; i < n_boxes; i++)
                if (boxes[i].w < 30 && holds(&title, &boxes[i])) { point_at(&boxes[i]); tap = 8; stale |= PAD_SQUARE; break; }
    }
}

/* The shoulder buttons go round the screens that belong together. While trading the shop is one of them. */
static int in_ring(uint32_t screen, int trading, int way) {
    static const uint8_t ring[6] = {1, 2, 6, 5, 10, 3}, shop[4] = {7, 1, 2, 10};
    const uint8_t *r = trading ? shop : ring;
    int n = trading ? 4 : 6, i;
    for (i = 0; i < n && r[i] != screen; i++) {}
    return i == n ? 0 : r[(i + way + n) % n];
}
static void turn_page(CPU *c, uint32_t screen) {
    static int was;
    int way = held(PAD_R) - held(PAD_L), to;
    CPU at = *c;
    uint32_t args[2];
    if (way == was) return;
    was = way;
    if (!way) return;
    to = in_ring(screen, (guest_call(c, 0x406390u, 0, 0) & 0xff) != 0, way);
    if (!to) return;
    args[0] = (uint32_t)to;
    args[1] = 0;
    if (to == 1) {                              /* wants a byte: 0 = whole inventory */
        args[1] = c->r[ESP] - 256;
        wr32(args[1], 0);
    }
    c->r[ESP] -= 512;
    if (rd32(0x5b67f4u)) {
        /* the page that is left must not end the trading: the game's own arrows clear these marks too */
        static const uint32_t ends[4] = {0x5b6428u, 0x5c100cu, 0x5f93a0u, 0x5c1a9cu};
        for (int i = 0; i < 4; i++) wr32(ends[i], rd32(ends[i]) & ~6u);
    }
    guest_call(c, 0x412620u, 2, args);
    *c = at;
}

/* Saved games. The line the pointer rests on becomes the chosen one, as after a click: its picture shows, and the
 * game's Delete button means that line. X on a line saves or loads at once, Square asks to delete it. */
#define SAVE_CHOSEN 0x5e360cu       /* line on the screen, -1: none */
#define SAVE_FIRST 0x5c5b9cu        /* how far the list is scrolled */
#define SAVE_COUNT 0x5c596cu
#define SAVE_SLOT(i) (0x5e3640u + 0x130u * (uint32_t)(i))       /* -1: the "new saved game" line */
static int asked_delete;            /* the question that comes up next is ours: start on "no" */
static int save_line(CPU *c) {      /* the line under the pointer, -1: none */
    uint32_t g = rd32(G_LAYOUT), all = 0xffffffffu;
    int n = (int)rd32(SAVE_COUNT) - (int)rd32(SAVE_FIRST), shown = (int)rd32(0x580628u + 4 * g), h;
    int x = (int)cursor_x - (int)rd32(0x580604u + 8 * g), y = (int)cursor_y - (int)rd32(0x580608u + 8 * g);
    CPU at = *c;
    h = (int)guest_call(c, 0x508300u, 1, &all);
    *c = at;
    if (n > shown) n = shown;
    return h > 0 && x >= 0 && x < (int)rd32(0x58061cu + 4 * g) && y >= 0 && y / h < n ? y / h : -1;
}
static void choose_save(CPU *c, int line) {
    uint32_t a = (uint32_t)line;
    CPU at = *c;
    guest_call(c, 0x425c10u, 1, &a);
    *c = at;
}
static void step_saves(CPU *c, int fresh) {
    static int was, was_square, on_line, wait, resting, rest_line = -1, rest_first;
    int x = held(PAD_CROSS), square = held(PAD_SQUARE), line = save_line(c), first = (int)rd32(SAVE_FIRST);
    if (fresh) wait = on_line = 0, rest_line = -1;
    if (by_buttons) {
        if (line >= 0 && (line != rest_line || first != rest_first)) {
            rest_line = line; rest_first = first;
            resting = 6;                                        /* not for every line that is only passed */
        } else if (resting && (line < 0 || !--resting)) {
            resting = 0;
            if (rest_line >= 0) choose_save(c, rest_line);
        }
    }
    if (x && !was) on_line = line >= 0;
    if (!x && was && on_line && line >= 0) wait = 4;
    was = x;
    if (square && !was_square && !x && !wait && line >= 0 && rd32(SAVE_SLOT(line + first)) != 0xffffffffu) {
        CPU at;
        choose_save(c, line);
        resting = 0;
        at = *c;
        plat_log("saved games: asking to delete line %d, %s", line + first, (const char *)HOST(SAVE_SLOT(line + first) - 0x20));
        asked_delete = 1;
        guest_call(c, 0x4266c0u, 0, 0);
        *c = at;
    }
    was_square = square;
    if (wait && !--wait && (int32_t)rd32(SAVE_CHOSEN) >= 0) {
        CPU at = *c;
        plat_log("saved games: line %d chosen to %s", (int)rd32(SAVE_CHOSEN), rd8(0x5f4a46u) ? "save" : "load");
        guest_call(c, 0x4262f0u, 0, 0);
        *c = at;
    }
}

/* the game's own test (0x43b76d) for "a click means attack" */
static int hostile(CPU *c, uint32_t e) {
    uint32_t v;
    c->r[ECX] = e;
    v = guest_call(c, 0x461B60u, 0, 0);
    return v == 2 || v == 3;
}

/* tests only: walk to the nearest living non-party character that is not for talking */
static void hunt(CPU *c) {
    static int wait;
    uint32_t player = rd32(G_PLAYER), e, best = 0, n, a[4];
    float d, near_ = 1e9f;
    CPU at = *c;
    if (!player || !test_hunt) return;
    for (e = rd32(G_BEINGS + 4), n = 0; e && e != G_BEINGS && n < 2000; e = rd32(e + 4), n++) {
        uint32_t type = rd32(e + 0xC);
        float dx = rdf32(e + 0x10) - rdf32(player + 0x10), dz = rdf32(e + 0x18) - rdf32(player + 0x18);
        a[0] = rd32(e + 0x80);
        if (e == player || !(rd32(e + 0x84) & 1) || !IS_CREATURE(type) || !hostile(c, e)) continue;
        if (guest_call(c, 0x433EB0u, 1, a)) continue;
        d = dx * dx + dz * dz;
        if (d < near_) near_ = d, best = e;
    }
    if (best && wait-- <= 0) {
        wait = 30;
        plat_log("hunt: enemy %x type %u at distance %d, hp %d, mine %d", best, rd32(best + 0xC), (int)sqrtf(near_),
                 (int)rdf32(best + 0x5F8), (int)rdf32(player + 0x5F8));
        if (near_ > 100) {
            uint32_t pos = c->r[ESP] - 256;
            for (n = 0; n < 12; n += 4) wr32(pos + n, rd32(best + 0x10 + n));
            c->r[ESP] -= 512;
            a[0] = pos; a[1] = 1;
            a[1] = guest_call(c, 0x477600u, 2, a);
            a[0] = pos; a[2] = 0xf423f; a[3] = 1;
            c->r[ECX] = player;
            guest_call(c, 0x455F50u, 4, a);
        }
    }
    if (best && test_hunt == 2 && near_ < 180) {
        /* X every half second to attack, and as soon as the chain symbol shows */
        static int t;
        t++;
        if (t % 24 < 3 || (chain_open && t % 6 < 3)) pad.buttons |= PAD_CROSS;
    }
    *c = at;
}

/* tests only: ask the travel question, as if the character had stepped on a city: to the world map,
 * and from there to Lenele */
static void travel(void) {
    uint32_t player = rd32(G_PLAYER), to, i;
    if (!test_travel || !player || rd32(0x24902c4u) || rd32(G_SCREEN) != SCREEN_PLAY) return;
    to = !strcmp((const char *)HOST(0x60a2c8u), "worldmap1") ? 0x59485cu : 0x5945ecu;
    if (getenv("SUMMONER_LEVEL") && strcmp((const char *)HOST(0x60a2c8u), getenv("SUMMONER_LEVEL"))) to = guest_string(getenv("SUMMONER_LEVEL"));
    for (i = 0; i < 12; i += 4) wr32(0x2493a08u + i, rd32(player + 0x10 + i));     /* where "no" puts it back */
    wr32(0x24902a4u, to);
    wr32(0x2490c60u, 1);
    wr32(0x24902c4u, to);
    plat_log("test: travel question for %s", (const char *)HOST(to));
}

/* tests only: walk to the nearest filled box (1) or door (2) */
static void go_to_thing(CPU *c) {
    static int wait;
    uint32_t player = rd32(G_PLAYER), i, o, best = 0, n, left = 0, k = 0;
    float d, near_ = 1e9f;
    static int told;
    CPU at = *c;
    if (!test_goto) wait = 0;
    if (!player || !test_goto || wait-- > 0) return;
    wait = test_goto == 2 ? 0 : 30;
    n = test_goto == 1 ? rd32(G_USABLE_COUNT) : rd32(G_OBJECT_COUNT);
    for (i = 0; i < n; i++) {
        uint32_t e = G_USABLES + i * 0x10C;
        o = test_goto == 1 ? rd32(e) : rd32(G_OBJECTS) + i * 0x70;
        if (!o || (rd32(o + 8) & 0x80)) continue;
        if (test_goto == 1 ? (rd32(e + 0x104) & 1) || (int)rd32(e + 0x108) < 1 : !(rd32(o + 8) & 0x100)) continue;
        left++;
        if (test_goto == 2) {
            uint32_t rec = guest_call(c, 0x4768c0u, 1, &o), can = guest_call(c, 0x477310u, 1, &o) & 0xff;
            *c = at;
            if (!told) plat_log("door %s: can be used %u, state %d, floor %d/10, middle %d/10", GSTR(rd32(o)), can, (int16_t)rd16(rec + 4),
                     (int)(rdf32(rec + 0x4c) * 10), (int)(rdf32(o + 0x18) * 10));
            if (k++ == (uint32_t)atoi(getenv("SUMMONER_DOOR") ? getenv("SUMMONER_DOOR") : "0")) { near_ = 99; best = o; }
            continue;
        }
        d = hypotf(rdf32(o + 0x14) - rdf32(player + 0x10), rdf32(o + 0x1C) - rdf32(player + 0x18));
        if (d < near_) near_ = d, best = o;
    }
    told = test_goto == 2;
    if (!best) return;
    if (test_goto != 2) plat_log("goto: %s, distance %d, %u left, gold %u", GSTR(rd32(best)), (int)near_, left, rd32(0x971868u));
    if (near_ < 4) return;
    if (test_goto == 2) {                       /* walls send it back, so the door comes to the player instead */
        uint32_t out = c->r[ESP] - 256, ask[3], rec;
        c->r[ESP] -= 512;
        for (i = 0; i < 12; i += 4) wr32(best + 0x14 + i, rd32(player + 0x10 + i));
        wrf32(best + 0x14, rdf32(best + 0x14) + 2.4f);
        rec = guest_call(c, 0x4768c0u, 1, &best);
        for (i = 0; i < 12; i += 4) {           /* closed, open and floor: the object is put back there every frame */
            wr32(rec + 0x0c + i, rd32(best + 0x14 + i));
            wr32(rec + 0x28 + i, rd32(best + 0x14 + i));
            wr32(rec + 0x48 + i, rd32(best + 0x14 + i));
        }
        ask[0] = out; ask[1] = out + 4; ask[2] = best;
        wr32(out, 0); wr32(out + 4, 0);
        c->r[ECX] = 0x2493a38u;
        guest_call(c, 0x4d1110u, 3, ask);
        {
            static uint32_t was[0x8C / 4], was_out;
            if (was_out != rd32(out) || !was[0]) plat_log("goto: %s held here; open now: %u (%u)", GSTR(rd32(best)), rd32(out) & 0xff, rd32(out + 4));
            was_out = rd32(out);
            for (i = 0; i < 0x8C / 4; i++) {
                uint32_t now = rd32(rec + i * 4);
                if (was[0] > 1 && now != was[i]) plat_log("goto: door record +%x: %x -> %x", i * 4, was[i], now);
                was[i] = now;
            }
            was[0] = was[0] ? 2 : 1;
        }
        *c = at;
        return;
    }
    /* put down beside it, as it cannot be walked into */
    wrf32(player + 0x10, rdf32(best + 0x14) + 2.4f);
    wrf32(player + 0x14, rdf32(best + 0x18));
    plat_log("goto: put at %d %d %d, thing at %d %d %d", (int)rdf32(player + 0x10), (int)rdf32(player + 0x14), (int)rdf32(player + 0x18),
             (int)rdf32(best + 0x14), (int)rdf32(best + 0x18), (int)rdf32(best + 0x1C));
    wrf32(player + 0x18, rdf32(best + 0x1C));
}

/* The keys that go with the four chain attacks are the D-pad here: change their names wherever they are shown */
static void name_directions(void) {
    static const struct { uint32_t at; const char *was, *is; } names[4] = {
        {0x25ce054u, "CAPS", "Right"}, {0x25ce058u, "SHFT", "Down"}, {0x25ce05cu, "CTRL", "Left"}, {0x25ce060u, "ALT", "Up"}};
    static uint32_t ours[4];
    int i;
    for (i = 0; i < 4; i++) {
        uint32_t now = rd32(names[i].at);
        if (!now || now == ours[i] || strcmp((const char *)HOST(now), names[i].was)) continue;
        if (!ours[i]) ours[i] = guest_string(names[i].is);
        wr32(names[i].at, ours[i]);
    }
}

/* once per frame, from the game's message loop */
static float score_flat(uint32_t player, uint32_t pos, float range);
static uint32_t bits(float v) { uint32_t u; memcpy(&u, &v, 4); return u; }
/* ---- choosing who a spell or item is for ------------------------------
 * The game waits for a click on somebody (G_AIMING 0), on a place (1) or on an object (2). The D-pad steps through
 * those the spell can be used on, by the game's own rules (0x43b870), and the pointer stays on the one chosen.
 * Moving the stick lets go: then it is a free pointer again. */
#define G_SPELL 0x5bd8ecu           /* number of the spell, -1: none (an item) */
#define SPELLS 0x22e4f98u           /* 0x80 bytes each: range, +4 bit 0 is for enemies, +8 what it does to the undead or -1 */
static uint32_t aim_at;             /* the character chosen, 0: free pointer */
static int aim_free;
static float cam[12];               /* where the camera is, forward, and half a picture to the right and up */
static void read_camera(CPU *c) {
    static const float at_x[3] = {320, 640, 320}, at_y[3] = {240, 240, 0};
    int i, k;
    for (i = 0; i < 3; i++) {
        uint32_t out = c->r[ESP] - 256, args[3];
        float d = 0;
        CPU at = *c;
        args[0] = out; args[1] = bits(at_x[i]); args[2] = bits(at_y[i]);
        c->r[ESP] -= 512;
        guest_call(c, 0x50EBE0u, 3, args);
        *c = at;
        for (k = 0; k < 3; k++) {
            if (!i) cam[k] = rdf32(out + 4 * (uint32_t)k);
            cam[3 + 3 * i + k] = rdf32(out + 12 + 4 * (uint32_t)k);
        }
        if (!i) continue;
        for (k = 0; k < 3; k++) d += cam[3 + k] * cam[3 + 3 * i + k];
        for (k = 0; k < 3; k++) cam[3 + 3 * i + k] = cam[3 + 3 * i + k] / d - cam[3 + k];
    }
}
/* where on the 640x480 picture a place in the world is; 0: behind the camera */
static int on_picture(uint32_t pos, float up, float *x, float *y) {
    float q[3], z = 0, sx = 0, sy = 0, xx = 0, yy = 0;
    int k;
    for (k = 0; k < 3; k++) q[k] = rdf32(pos + 4 * (uint32_t)k) + (k == 1 ? up : 0) - cam[k];
    for (k = 0; k < 3; k++) {
        z += q[k] * cam[3 + k];
        sx += q[k] * cam[6 + k]; xx += cam[6 + k] * cam[6 + k];
        sy += q[k] * cam[9 + k]; yy += cam[9 + k] * cam[9 + k];
    }
    if (z < 0.1f || xx <= 0 || yy <= 0) return 0;
    *x = 320 + 320 * sx / xx / z;
    *y = 240 - 240 * sy / yy / z;
    return 1;
}
static int may_aim_at(CPU *c, uint32_t e) {
    uint32_t player = rd32(G_PLAYER), type = rd32(e + 0xC), spell = rd32(G_SPELL), row = SPELLS + 0x80u * spell, a;
    int alive = rdf32(e + 0x5F8) > 0, ok;
    float dx = rdf32(e + 0x10) - rdf32(player + 0x10), dy = rdf32(e + 0x14) - rdf32(player + 0x14), dz = rdf32(e + 0x18) - rdf32(player + 0x18);
    CPU at = *c;
    if ((rd32(e + 0x84) & 3) != 3 || !(type == 4 || type == 7 || IS_CREATURE(type))) return 0;
    if (alive == (spell == 3 || spell == 5)) return 0;          /* these two are for the dead */
    if (spell >= 256) return type == 7;                         /* an item: the party */
    if (rd32(G_AIMING) == 1) {                                  /* a place: at anybody's feet */
        c->r[ECX] = player;
        ok = type == 7 || (guest_call(c, 0x461AD0u, 1, &e) & 0xff);
        *c = at;
        return ok && dx * dx + dy * dy + dz * dz <= rdf32(row) * rdf32(row);
    }
    a = 0x10;
    c->r[ECX] = e;
    ok = guest_call(c, 0x455950u, 1, &a) & 0xff;
    if (ok) ok = rd32(row + 8) != 0xffffffffu;
    else if (rd32(row + 4) & 1) {
        c->r[ECX] = player;
        ok = guest_call(c, 0x461AD0u, 1, &e) & 0xff;
    } else ok = type == 7;
    *c = at;
    return ok && dx * dx + dy * dy + dz * dz <= rdf32(row) * rdf32(row);
}
/* way 0: the best one to begin with, otherwise the next to the right (1) or left (-1), around at the ends */
static uint32_t aim_next(CPU *c, int way) {
    uint32_t player = rd32(G_PLAYER), e, best = 0, end = 0;
    float bx = 0, ex = 0, now = cursor_x, x, y;
    int n;
    if (aim_at && on_picture(aim_at + 0x10, 0, &x, &y)) now = x;
    for (e = rd32(G_BEINGS + 4), n = 0; e && e != G_BEINGS && n < 2000; e = rd32(e + 4), n++) {
        if (!way && rd32(G_AIMING) == 1 && rd32(e + 0xC) == 7) continue;       /* not at one's own feet first */
        if (!may_aim_at(c, e) || !on_picture(e + 0x10, 0, &x, &y)) continue;
        if (!way) {
            /* who is hurt the most of one's own, whoever is nearest of the others */
            float s = rd32(e + 0xC) == 7 ? rdf32(e + 0x5F8) - 10000 : score_flat(player, e + 0x10, 1e6f);
            if (x < 0 || x > 640 || y < 0 || y > 480) s += 1000;
            if (!best || s < bx) best = e, bx = s;
            continue;
        }
        if ((x < -20 || x > 660 || y < -20 || y > 500) && rd32(e + 0xC) != 7) continue;     /* out of sight */
        if (e == aim_at) continue;
        if ((x - now) * (float)way > 0 && (!best || (x - bx) * (float)way < 0)) best = e, bx = x;
        if (!end || (x - ex) * (float)way < 0) end = e, ex = x;
    }
    return best ? best : end ? end : aim_at;
}
static void step_aim(CPU *c) {
    static int was_aiming, was_way;
    int kind = (int)rd32(G_AIMING), way = held(PAD_RIGHT | PAD_DOWN) ? 1 : held(PAD_LEFT | PAD_UP) ? -1 : 0, fresh = aiming && !was_aiming;
    uint32_t old = aim_at, spell = rd32(G_SPELL);
    was_aiming = aiming;
    if (!aiming) { aim_at = 0; was_way = way; return; }
    if (fresh) aim_at = 0, aim_free = 0, was_way = way;
    if (pad.lx != 0 || pad.ly != 0 || pad.touch) aim_at = 0, aim_free = 1;
    if (kind > 1 || !by_buttons) { aim_at = 0; return; }
    read_camera(c);
    if (aim_at) {       /* still there, and still possible? */
        uint32_t e = rd32(G_BEINGS + 4);
        int n;
        for (n = 0; e && e != G_BEINGS && e != aim_at && n < 2000; n++) e = rd32(e + 4);
        if (e != aim_at || !may_aim_at(c, e)) aim_at = 0;
    }
    if (way && way != was_way) aim_free = 0, aim_at = aim_next(c, way);
    /* a place on the ground: begin at an enemy, but creatures are summoned at one's own feet */
    else if (!aim_at && !aim_free && (!kind || !(spell >= 0x26 && spell <= 0x35))) aim_at = aim_next(c, 0);
    was_way = way;
    if (aim_at) {
        float x, y;
        if (on_picture(aim_at + 0x10, kind ? 0 : 1.0f, &x, &y)) {
            cursor_x = clampf(x, 12, 628);
            cursor_y = clampf(y, 24, 385);      /* not on the bar at the bottom, where a click means something else */
        }
    }
    if (fresh || aim_at != old)
        plat_log("aiming spell %d, kind %d: at character %x of kind %d, health %d, pointer %d %d", (int)spell, kind, aim_at,
                 aim_at ? (int)rd32(aim_at + 0xC) : -1, aim_at ? (int)rdf32(aim_at + 0x5F8) : 0, (int)cursor_x, (int)cursor_y);
}

void input_pump(CPU *c) {
    static uint64_t last;
    static uint32_t last_screen = 0xffffffffu;
    static int touch_frames, x_chains, x_was, was_question, fresh;
    int answers;
    uint64_t now = plat_us();
    float dt = clampf((float)(now - last) / 1e6f, 0, 0.1f);
    uint32_t screen = rd32(G_SCREEN);
    int play = screen == SCREEN_PLAY;
    int scene = (rd32(G_FLAGS) & 0x20) && rd32(G_SCENE);
    last = now;
    memset(&pad, 0, sizeof pad);
    plat_pad(&pad);
#ifdef MOVIES
    if (screen == SCREEN_TITLE) {   /* Select plays the movie that otherwise only comes after the long credits */
        static uint32_t held;
        uint32_t select = pad.buttons & PAD_SELECT;
        if (select && !held && !was_question) {
            movie_play("geeks.bik");
            memset(&pad, 0, sizeof pad);
            plat_pad(&pad);
            stale |= pad.buttons;
        }
        held = select;
        pad.buttons &= ~PAD_SELECT;
    }
#endif
    if (test_cast >= 0) {       /* tests only: as if this spell had been chosen */
        wr32(0x5bd8ecu, (uint32_t)test_cast);
        wr32(G_AIMING, (uint32_t)test_cast_kind);
        plat_log("test: spell %d, range %d, flags %x", test_cast, (int)rdf32(0x22e4f98u + 0x80u * (uint32_t)test_cast),
                 rd32(0x22e4f9cu + 0x80u * (uint32_t)test_cast));
        test_cast = -1;
    }
    aiming = play && rd32(G_AIMING) != 0xffffffffu;
    hunt(c);
    travel();
    go_to_thing(c);
    name_directions();
    texts_pump();
    if (test_tutorial >= 0) {   /* tests only: show one of the five tutorials */
        uint32_t a = (uint32_t)test_tutorial;
        CPU at = *c;
        guest_call(c, 0x42ed00u, 1, &a);
        *c = at;
        test_tutorial = -1;
    }
    if (test_screen >= 0) {     /* tests only: go to a screen */
        uint32_t a[2] = {(uint32_t)test_screen, c->r[ESP] - 256};
        CPU at = *c;
        c->r[ESP] -= 512;
        wr32(a[1], 0);
        if (test_screen == 7 || test_screen == 20) {
            uint32_t who = rd32(G_PLAYER);
            plat_log("shops here: %u, first %s", rd32(0x24902a0u), rd32(0x24902a0u) ? GSTR(rd32(0x2490ca0u)) : "-");
            if (test_screen == 7) wr32(0x5b67f4u, rd32(0x24902a0u) ? 0x2490ca0u : 0);
            wr32(a[1], who);
        }
        if (getenv("SUMMONER_POINTS") && rd32(G_PLAYER)) {      /* skill points to spend */
            uint32_t who = rd32(rd32(G_PLAYER) + 0x80), sheet = guest_call(c, 0x433EB0u, 1, &who);
            if (sheet) wr32(sheet + 0x17c, 5), wr16(rd32(G_PLAYER) + 0x600, 9);
        }
        guest_call(c, 0x412620u, 2, a);
        *c = at;
        test_screen = -1;
    }
    stick(&pad.lx, &pad.ly);
    stick(&pad.rx, &pad.ry);
    if (screen != last_screen) {
        plat_log("screen %u (was %d)", screen, (int)last_screen);
        last_screen = screen;
        stale = pad.buttons;
        fresh = 1;
        if (getenv("SUMMONER_BOXES") && !play) {
            int i;
            scan(c, screen);
            for (i = 0; i < n_boxes; i++) plat_log("  box %d: %d %d  %d x %d", i, boxes[i].x, boxes[i].y, boxes[i].w, boxes[i].h);
        }
    }
    answers = (int)question_count();
    if (answers && !was_question) {
        plat_log("question: %s / %s / %s", (const char *)HOST(0x5bd391u), (const char *)HOST(0x5bd4a0u),
                 answers > 1 ? (const char *)HOST(0x5bd4c0u) : "-");
        stale = pad.buttons;
        /* "are you sure?" (delete, new game, quit) starts on "no", the others on "yes" */
        question_chosen = asked_delete || strstr((const char *)HOST(0x5bd391u), "sure") ? answers - 1 : 0;
        asked_delete = 0;
        question_was = stick_way();         /* still pushed from walking: that is not a choice */
    }
    if (!answers && was_question) {
        stale = pad.buttons;                /* the press that answered must not act on what is behind the box */
        if (screen == SCREEN_SAVES) fresh = 1;                          /* the list may be shorter now */
    }
    was_question = answers;
    {   /* the press that closes the tutorial must not also act in the world, nor one from before skip its first page */
        static int was_tutorial;
        int tutorial = rd32(G_TUTORIAL) != 0;
        if (tutorial != was_tutorial) stale |= pad.buttons;
        was_tutorial = tutorial;
    }
    {   /* nor the one that cast or cancelled a spell */
        static int was_aiming;
        if (was_aiming && !aiming) stale |= pad.buttons;
        was_aiming = aiming;
    }
    /* a press that opened a screen must not also act inside it */
    stale &= pad.buttons;
    pad.buttons &= ~stale;
    memset(want_key, 0, sizeof want_key);
    want_mouse[0] = held(PAD_CROSS);
    want_mouse[1] = 0;
    walking = 0;
    if (pad.touch) by_buttons = 0;
    else if (pad.buttons || pad.lx != 0 || pad.ly != 0 || pad.rx != 0 || pad.ry != 0) by_buttons = 1;

    if (answers) {
        /* nothing else of the game reacts while it waits for the answer */
        if (by_buttons) step_answers(c, answers);
        want_mouse[0] = held(PAD_CROSS) || (held(PAD_CIRCLE) && circle_is_no(answers));
    } else if (play) {
        want_key[K_S] = held(PAD_SQUARE);           /* skills */
        want_key[K_C] = held(PAD_CIRCLE);           /* spells */
        want_key[K_ESC] = held(PAD_TRIANGLE) || (scene && held(PAD_START));     /* pause menu, skip scene */
        want_key[K_ENTER] = held(PAD_L);            /* L1: draw weapon */
        want_key[K_H] = held(PAD_R);                /* R1: solo mode */
        want_key[K_TAB] = held(PAD_L2 | PAD_R2);    /* next party member */
        want_key[K_F12] = held(PAD_L3);             /* camera mode */
        want_key[K_M] = held(PAD_SELECT);
        want_key[K_SPACE] = held(PAD_START) && !scene;
        want_key[K_I] = held(PAD_R3);               /* inventory: not in the PC pause menu */
        /* Chain attacks are a right click in the PC game; the key held with it picks one of the four
         * slots, none means the next in turn. D-pad: that slot. X while the symbol shows: next in turn. */
        want_key[K_ALT] = held(PAD_UP);
        want_key[K_CAPS] = held(PAD_RIGHT);
        want_key[K_SHIFT] = held(PAD_DOWN);
        want_key[K_CTRL] = held(PAD_LEFT);
        if (!held(PAD_CROSS)) x_chains = 0;
        else if (!x_was && chain_open) x_chains = 1;
        x_was = held(PAD_CROSS);
        if (x_chains) want_mouse[0] = 0;
        want_mouse[1] = x_chains || held(PAD_UP | PAD_RIGHT | PAD_DOWN | PAD_LEFT);
        if (rd32(G_TUTORIAL) && by_buttons) {       /* a page is up: the game wants a click inside it, or the space bar */
            want_key[K_SPACE] = held(PAD_CROSS | PAD_START);
            want_mouse[0] = want_mouse[1] = 0;
        }
        want_key[K_LEFT] = pad.rx < -0.3f;
        want_key[K_RIGHT] = pad.rx > 0.3f;
        want_key[K_UP] = pad.ry < -0.4f;
        want_key[K_DOWN] = pad.ry > 0.4f;
        step_aim(c);
        if (aiming) {
            /* choosing where a spell goes: the stick moves the pointer, X confirms, Circle cancels */
            place_cursor(cursor_x + pad.lx * 420 * dt, cursor_y + pad.ly * 420 * dt, 8);
            want_mouse[1] = held(PAD_CIRCLE);
            want_key[K_C] = want_key[K_ALT] = want_key[K_CAPS] = want_key[K_SHIFT] = want_key[K_CTRL] = 0;
        } else if (by_buttons) {
            place_cursor(320, 250, 8);          /* unseen, on the ground at the character */
        }
        if (!aiming && (pad.lx != 0 || pad.ly != 0)) {
            walking = 1;
            walk_speed = sqrtf(pad.lx * pad.lx + pad.ly * pad.ly);
            walk_x = pad.lx / walk_speed;
            walk_y = pad.ly / walk_speed;
        }
    } else {
        /* Menus are made for a mouse. Stick and D-pad step from button to button; the right stick
         * moves the pointer freely, and so does the left one where there is nothing to step through. */
        int stepped = 0;
        if (by_buttons && screen == SCREEN_TALK) stepped = step_replies(c);
        else if (by_buttons && !fresh && screen == SCREEN_OPTIONS && step_slider(c)) stepped = 1;
        else if (by_buttons) stepped = step_menu(c, screen, fresh);
        if (!stepped || screen == SCREEN_MAP) place_cursor(cursor_x + pad.lx * 420 * dt, cursor_y + pad.ly * 420 * dt, 1);
        if (screen != SCREEN_TALK) place_cursor(cursor_x + pad.rx * 420 * dt, cursor_y + pad.ry * 420 * dt, 1);
        want_mouse[1] = held(PAD_SQUARE);           /* item options */
        if (screen == SCREEN_ITEMS && by_buttons) x_on_items(c, screen);
        else if (by_buttons) on_popup(c, screen);
        if (screen == SCREEN_CHARACTER && by_buttons) x_on_chains(c);
        want_key[K_ESC] = held(PAD_CIRCLE | PAD_TRIANGLE | PAD_START);
        want_key[K_TAB] = held(PAD_SELECT | PAD_L2 | PAD_R2);       /* next character */
        if (screen == SCREEN_SAVES) {
            want_mouse[1] = 0;
            step_saves(c, fresh);
        }
        fresh = 0;
        if (screen == SCREEN_SHOP && by_buttons) step_shop(c);
        turn_page(c, screen);
    }

    /* touch: point first, press on the next frame so the game sees the hover */
    touch_frames = pad.touch ? touch_frames + 1 : 0;
    if (pad.touch) {
        place_cursor(pad.tx, pad.ty, play && !answers ? 8.0f : 1.0f);
        if (touch_frames > 1) want_mouse[0] = 1;
    }
    if (want_mouse[1] && !mouse_down[1] && play && !aiming && !answers)
        plat_log("chain attack asked, symbol %s", chain_open ? "showing" : "not showing");
    if (chain_open) chain_open--;
    send_changes(c);
}

/* the game has just found that a chain attack is possible now (0x43cb4d) */
void input_chain(CPU *c) { (void)c; chain_open = 2; }


/* Called inside the game's own mouse-to-command function (0x4345c5), ESI = the command:
 * flags, x, y. Flag 0x10 is "keep walking toward the cursor", 4 is a click.
 * After a click on something the game ignores 0x10 until the next click, so that holding the
 * button does not cancel an attack. For the stick that ends when it is let go or turned
 * clearly, or after a moment. */
void input_walk(CPU *c) {
    static float at_x, at_y;
    static uint64_t since;
    static int blocked;
    uint32_t cmd = c->r[ESI], flags = rd32(cmd);
    if (by_buttons && !aiming) flags &= ~0x10u;     /* a held X is not a held mouse button */
    if (flags & 4) {
        blocked = walking;
        at_x = walk_x; at_y = walk_y; since = plat_us();
    } else if (walking) {
        if (blocked && (walk_x * at_x + walk_y * at_y < 0.7f || plat_us() - since > 1200000)) blocked = 0;
        if (!blocked) {
            wr8(G_MAY_WALK, 1);
            flags |= 0x10u;
        } else if (rd8(G_MAY_WALK)) flags |= 0x10u;         /* the click did nothing: carry on */
    } else blocked = 0;
    wr32(cmd, flags);
}

/* direction into the world of a point on the 640x480 picture, flattened */
static void look(CPU *c, float x, float y, float *dx, float *dz) {
    uint32_t out = c->r[ESP] - 256, args[3];
    CPU at = *c;
    args[0] = out; args[1] = bits(x); args[2] = bits(y);
    c->r[ESP] -= 512;
    guest_call(c, 0x50EBE0u, 3, args);          /* fills origin and direction, 3 floats each */
    *c = at;
    *dx = rdf32(out + 12);
    *dz = rdf32(out + 20);
}

/* At the start of the game's "walk toward the cursor" (0x43b260). The original turns the
 * cursor into a point on the ground, so the direction depended on where the character
 * stood on the screen. With the stick: straight in the pushed direction as the camera sees it. */
int input_steer(CPU *c) {
    float ax, az, bx, bz, fx, fz, rx, rz, n, x, z, speed;
    uint32_t args[3], player = rd32(G_PLAYER);
    CPU at;
    if (!walking || !player) return 0;
    look(c, 0, 240, &ax, &az);
    look(c, 640, 240, &bx, &bz);
    fx = ax + bx; fz = az + bz;                 /* forward: between the left and right edges */
    rx = bx - ax; rz = bz - az;                 /* right */
    n = sqrtf(fx * fx + fz * fz); if (n < 1e-5f) return 0;
    fx /= n; fz /= n;
    n = sqrtf(rx * rx + rz * rz); if (n < 1e-5f) return 0;
    rx /= n; rz /= n;
    x = rx * walk_x - fx * walk_y;
    z = rz * walk_x - fz * walk_y;
    n = sqrtf(x * x + z * z); if (n < 1e-5f) return 0;
    face_x = x / n; face_z = z / n;
    speed = walk_speed > 0.8f ? 1.0f : walk_speed;
    args[0] = bits(face_x * speed); args[1] = 0; args[2] = bits(face_z * speed);
    at = *c;
    c->r[ECX] = player;
    guest_call(c, 0x455E00u, 3, args);
    *c = at;
    c->r[ESP] += 4;                             /* return to the caller, which removes the arguments */
    return 1;
}

/* X works on whoever or whatever is nearest, preferring what the character faces. Called where
 * the game has just worked out what is under the pointer: EDI = object, ESI = character
 * (0 = look under the pointer), EBX = the command. */
#define TALK_RANGE 6.0f
#define FIGHT_RANGE 14.0f
static float score_flat(uint32_t player, uint32_t pos, float range) {      /* doors: the middle of a gate is high up */
    float dx = rdf32(pos) - rdf32(player + 0x10), dz = rdf32(pos + 8) - rdf32(player + 0x18);
    float d = sqrtf(dx * dx + dz * dz), facing;
    if (d > range) return 1e9f;
    facing = d > 0.01f ? (dx * face_x + dz * face_z) / d : 1;
    return d * (1.5f - 0.5f * facing) + 0.3f;
}
static float score(uint32_t player, uint32_t pos, float range) {
    float dy = rdf32(pos + 4) - rdf32(player + 0x14);
    return dy > 3 || dy < -3 ? 1e9f : score_flat(player, pos, range);
}
/* the game's own limits: 5 steps in a straight line for a box or barrel, 6 along the ground for a door */
#define CLICK_RANGE 5.0f
#define DOOR_RANGE 6.0f
static int within(uint32_t player, uint32_t pos, float range) {
    float dx = rdf32(pos) - rdf32(player + 0x10), dy = rdf32(pos + 4) - rdf32(player + 0x14), dz = rdf32(pos + 8) - rdf32(player + 0x18);
    return dx * dx + dy * dy + dz * dz <= range * range;
}
static int no_pick;
void input_no_pick(CPU *c) { if (no_pick) c->r[ESI] = 0; }
void input_target(CPU *c) {
    uint32_t player = rd32(G_PLAYER), e, i, n, being = 0, thing = 0, args[2];
    float best = 1e9f, s;
    int click = (rd32(c->r[EBX]) & 4) != 0;
    no_pick = 0;
    if (aiming && aim_at && by_buttons && rd32(G_AIMING) == 0) {       /* the one chosen, whoever stands in front */
        c->r[ESI] = aim_at;
        if (click) plat_log("spell or item %d used on character %x", (int)rd32(G_SPELL), aim_at);
        return;
    }
    if (!by_buttons || aiming || !player || c->r[ESI]) return;
    no_pick = 1;
    for (e = rd32(G_BEINGS + 4), n = 0; e && e != G_BEINGS && n < 2000; e = rd32(e + 4), n++) {
        uint32_t type = rd32(e + 0xC), flags = rd32(e + 0x84);
        int living = type == 4 || type == 7 || IS_CREATURE(type);
        if (e == player || (flags & 3) != 3 || !(living || type == 3 || type == 11)) continue;
        s = score(player, e + 0x10, living ? FIGHT_RANGE : TALK_RANGE);
        if (s >= best) continue;
        if (living) {
            if (type == 7 && rdf32(e + 0x5F8) <= 0) s += 3;     /* the dead come last */
            args[0] = rd32(e + 0x80);
            if (s >= best || guest_call(c, 0x433EB0u, 1, args)) continue;     /* one of the party */
            if (IS_CREATURE(type) && !hostile(c, e)) continue;
            args[0] = e;
            if (type == 4 && !guest_call(c, 0x43A460u, 1, args)) continue;     /* nothing to say, or too far to talk */
        }
        best = s; being = e;
    }
    /* things: only at a press, so that hidden ones are not given away by lighting up, and never in place of an enemy */
    if (click && !(being && IS_CREATURE(rd32(being + 0xC)))) {
        n = rd32(G_USABLE_COUNT);
        for (i = 0, e = G_USABLES; i < n && i < 72; i++, e += 0x10C) {
            /* boxes, barrels, wells with something in them; also what only has a text, such as a grave */
            uint32_t o = rd32(e);
            if (!o || (rd32(o + 8) & 0x80) || (rd32(e + 0x104) & 1)) continue;      /* 1: already emptied */
            if (!within(player, o + 0x14, CLICK_RANGE)) continue;
            s = score(player, o + 0x14, CLICK_RANGE) + ((int)rd32(e + 0x108) > 0 ? 0 : 2);
            if (s < best) best = s, being = 0, thing = o;
        }
        n = rd32(G_OBJECT_COUNT);
        for (i = 0, e = rd32(G_OBJECTS); e && i < n && i < 20000; i++, e += 0x70) {
            /* doors and chests, by the game's own test of the distance */
            if (!(rd32(e + 8) & 0x100) || (rd32(e + 8) & 0x80)) continue;
            s = score_flat(player, e + 0x14, DOOR_RANGE) + 1;
            if (s >= best) continue;
            args[0] = player; args[1] = e;
            if (guest_call(c, 0x476A30u, 2, args) & 0xff) best = s, being = 0, thing = e;
        }
    }
    if (click)
        plat_log("X: %s, distance score %d/10 (%u things) at %d %d %d", being ? "character" : thing ? GSTR(rd32(thing)) : "nothing near",
                 best < 1e8f ? (int)(best * 10) : 0, rd32(G_USABLE_COUNT),
                 (int)rdf32(player + 0x10), (int)rdf32(player + 0x14), (int)rdf32(player + 0x18));
    if (click && being) {
        /* already fighting this one: ordering the attack again would only restart the swing */
        static uint32_t fighting;
        uint32_t state[2] = {3, 0xffffffffu};
        int same = fighting == being && IS_CREATURE(rd32(being + 0xC));
        c->r[ECX] = player + 0x324;
        if (same && (guest_call(c, 0x473200u, 2, state) & 0xff)) wr32(c->r[EBX], rd32(c->r[EBX]) & ~4u);
        fighting = being;
    }
    if (being) c->r[ESI] = being;
    else if (thing) { c->r[EDI] = thing; }
    else if (click) wr32(c->r[EBX], rd32(c->r[EBX]) & ~4u);      /* nothing there: do not walk to the pointer */
}

/* the game's pointer (drawn by 0x432e60) is only shown when it does something */
int input_hide_pointer(CPU *c) { return by_buttons && !aiming && !question_count() && rd32(G_SCREEN) == SCREEN_PLAY && (c->r[ESP] += 4, 1); }
