/* The game's tutorial explains mouse and keyboard. Its pages are swapped here, in memory, for our own
 * about the Vita's buttons; the game files stay as they are. The game keeps a pointer to text number n
 * at 0x25cd4dc + 4n (strings.tbl). A page is only swapped if the first ten letters of what is there have
 * the expected checksum, so other languages are left alone. */
#include "guest.h"
#include "input.h"

#define TEXTS 0x25cd4dcu

static const struct { int n; uint32_t was; const char *is; } texts[] = {
    {686, 0xb38ff153u, "Game over.  Press X to go on"},
    {913, 0xb880dff3u, "Moving around\n\nThese pages show how to walk and how to turn the camera on the Vita.\n\nX turns the page.  Triangle closes the pages whenever you like."},
    {915, 0xa1b7a18du, "Push the left stick and your character goes that way.  A light push is a walk, a full push is a run."},
    {916, 0xffa472e0u, "X uses whatever is nearest:  a person to talk to, a door, a chest, something lying on the ground.  Face the one you want if there are several.  Touching it on the screen works as well.\n\nTriangle opens the menu.  Start pauses."},
    {917, 0xd37f57c6u, "The camera\n\nThe right stick turns the camera when you push it sideways, and moves it nearer or farther when you push it up or down."},
    {920, 0x767516f7u, "Fighting:  face an enemy and press X, or touch the enemy on the screen.  The red bar over an enemy shows how much health is left.  Yours is beside the portrait.  Someone whose bar is empty is dead."},
    {921, 0x15b3916cu, "One press is enough, your character keeps fighting that enemy.  When the chain symbol shows up, press X or a direction on the D-pad to add a chain attack.  If you are attacked and do nothing, your character still fights back."},
    {923, 0x0f1e375au, "Well fought!\n\nBeaten enemies sometimes drop gold or items.  Stand next to them and press X, or touch them on the screen."},
    {924, 0x2638d2b7u, "Hurt?  Circle opens the spells, where you can heal.  Potions are in the inventory:  tap the lower right of the rear touch pad, or touch Inventory at the bottom of the screen."},
    {925, 0xdd30019eu, "You are not alone any more!\n\nTap the upper part of the rear touch pad to play as the next member of the party, or touch a portrait."},
    {927, 0x7e75238fu, "R switches solo mode on and off.  In solo mode the others stay where they are, which helps when you want to sneak or solve a puzzle."},
    {928, 0x0f1e375au, "Summoning is possible now!\n\nSquare opens the skills.  Go to the creation tab, pick Summon with X, then choose one of the creatures in the list."},
};
#define N_TEXTS (sizeof texts / sizeof *texts)

static uint32_t checksum(const char *s) {           /* FNV-1a */
    uint32_t v = 2166136261u;
    int i;
    for (i = 0; i < 10 && s[i]; i++) v = (v ^ (uint8_t)s[i]) * 16777619u;
    return v;
}

void texts_pump(void) {
    static uint32_t ours[N_TEXTS];
    unsigned i;
    for (i = 0; i < N_TEXTS; i++) {
        uint32_t at = TEXTS + 4u * (uint32_t)texts[i].n, now = rd32(at);
        if (!now || now == ours[i] || checksum((const char *)HOST(now)) != texts[i].was) continue;
        if (!ours[i]) ours[i] = guest_string(texts[i].is);
        wr32(at, ours[i]);
    }
}
