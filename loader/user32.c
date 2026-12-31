/* Window, input, graphics, sound and video stand-ins. Drawing calls are
 * accepted and dropped for now; they will move to vitaGL. */
#include "guest.h"
#include "input.h"
#include "sound.h"
#include "movie.h"

#define API(name) static uint32_t api_##name(CPU *c)
#define RET(name, value) API(name) { (void)c; return (value); }
#define E_FAIL 0x80004005u

/* printf over guest varargs: args is the guest address of the first one */
static void gformat(char *out, size_t cap, const char *fmt, uint32_t args) {
    size_t n = 0;
    while (*fmt && n + 1 < cap) {
        char spec[32], conv;
        int k = 0, star[2], nstar = 0;
        if (*fmt != '%') { out[n++] = *fmt++; continue; }
        spec[k++] = *fmt++;
        while (*fmt && strchr("-+ #0123456789.*hlL", *fmt) && k < 28) {
            if (*fmt == '*') { star[nstar < 2 ? nstar++ : 1] = (int)rd32(args); args += 4; }
            if (*fmt != 'h' && *fmt != 'l' && *fmt != 'L') spec[k++] = *fmt;
            fmt++;
        }
        conv = *fmt ? *fmt++ : 0;
        spec[k++] = conv;
        spec[k] = 0;
        if (conv == '%') { out[n++] = '%'; continue; }
#define EMIT(v) (nstar == 2 ? snprintf(out + n, cap - n, spec, star[0], star[1], v) : \
                 nstar == 1 ? snprintf(out + n, cap - n, spec, star[0], v) : snprintf(out + n, cap - n, spec, v))
        if (strchr("diouxXc", conv)) { EMIT(rd32(args)); args += 4; }
        else if (strchr("eEfgG", conv)) { EMIT(rdf64(args)); args += 8; }
        else if (conv == 's') { EMIT(rd32(args) ? GSTR(rd32(args)) : "(null)"); args += 4; }
        else { EMIT(rd32(args)); args += 4; }
#undef EMIT
        n += strlen(out + n);
    }
    out[n < cap ? n : cap - 1] = 0;
}

API(wsprintfA) {
    char buf[1024];
    gformat(buf, sizeof buf, GSTR(ARG(1)), c->r[ESP] + 12);
    strcpy(GSTR(ARG(0)), buf);
    return (uint32_t)strlen(buf);
}
API(wvsprintfA) {
    char buf[1024];
    gformat(buf, sizeof buf, GSTR(ARG(1)), ARG(2));
    strcpy(GSTR(ARG(0)), buf);
    return (uint32_t)strlen(buf);
}

/* ---- windows and input ------------------------------------------------ */
API(MessageBoxA) {
    plat_log("game message box [%s]: %s", ARG(2) ? GSTR(ARG(2)) : "", ARG(1) ? GSTR(ARG(1)) : "");
    return 1;
}
RET(FindWindowA, 0)
RET(EnumWindows, 1)
/* Call a stdcall function inside the game (window procedures, callbacks). */
uint32_t guest_call(CPU *c, uint32_t fn, int n, const uint32_t *args) {
    CPU saved = *c;
    uint32_t result;
    while (n--) push32(c, args[n]);
    push32(c, 0);
    dispatch(c, fn);
    result = c->r[EAX];
    *c = saved;
    return result;
}

static uint32_t wndproc;
static int activation_sent;
API(RegisterClassExA) { wndproc = rd32(ARG(0) + 8); return 1; }

/* the game idles until Windows says its window is active */
static void send_activation(CPU *c) {
    static const uint32_t messages[3] = {0x001C, 0x0006, 0x0007};  /* ACTIVATEAPP, ACTIVATE, SETFOCUS */
    int i;
    if (activation_sent || !wndproc) return;
    activation_sent = 1;
    for (i = 0; i < 3; i++) {
        uint32_t args[4] = {0x100, messages[i], 1, 0};
        guest_call(c, wndproc, 4, args);
    }
}
API(CreateWindowExA) { plat_log("window created %dx%d", (int)ARG(6), (int)ARG(7)); return 0x100; }
RET(DefWindowProcA, 0)
RET(LoadIconA, 0x101)
RET(LoadCursorA, 0x102)
RET(ShowCursor, 0)
RET(ClipCursor, 1)
RET(ShowWindow, 0)
RET(SetForegroundWindow, 1)
RET(SetActiveWindow, 0x100)
RET(SetWindowPos, 1)
RET(SetWindowLongA, 0)
RET(SetWindowTextA, 1)
API(GetWindowTextA) { if (ARG(2)) wr8(ARG(1), 0); return 0; }
RET(AdjustWindowRect, 1)
API(GetClientRect) { uint32_t r = ARG(1); wr32(r, 0); wr32(r + 4, 0); wr32(r + 8, 640); wr32(r + 12, 480); return 1; }
RET(ClientToScreen, 1)
RET(ScreenToClient, 1)
API(GetSystemMetrics) { return ARG(0) == 0 ? 640 : ARG(0) == 1 ? 480 : 0; }
RET(SystemParametersInfoA, 1)
/* the game asks for messages once per frame: deliver input straight to its window */
uint32_t guest_message(CPU *c, uint32_t msg, uint32_t wparam, uint32_t lparam) {
    uint32_t args[4] = {0x100, msg, wparam, lparam};
    return wndproc ? guest_call(c, wndproc, 4, args) : 0;
}
void input_pump(CPU *c);
API(PeekMessageA) {
    static int inside;
    if (inside) return 0;
    inside = 1;
    send_activation(c);
    sound_timers(c);
    input_pump(c);
    inside = 0;
    return 0;
}
RET(TranslateMessage, 0)
RET(DispatchMessageA, 0)
/* "Quit game": it asks Windows to close its window (WM_DESTROY) and would then leave its message loop */
API(PostMessageA) { (void)c; if (ARG(1) == 2) guest_quit(); return 1; }
RET(PostQuitMessage, 0)
RET(GetMessageTime, (uint32_t)(plat_us() / 1000))
API(GetCursorPos) {
    int x, y;
    input_cursor(&x, &y);
    wr32(ARG(0), (uint32_t)x);
    wr32(ARG(0) + 4, (uint32_t)y);
    return 1;
}
API(SetCursorPos) { input_set_cursor((int)ARG(0), (int)ARG(1)); return 1; }
API(GetKeyboardState) { memset(HOST(ARG(0)), 0, 256); return 1; }
RET(SetKeyboardState, 1)
RET(OpenClipboard, 0)
RET(CloseClipboard, 1)
RET(GetClipboardData, 0)
RET(GetDC, 0x200)
RET(ReleaseDC, 1)
RET(ShellExecuteA, 33)
RET(CoInitialize, 0)
RET(CoUninitialize, 0)

/* ---- OpenGL ----------------------------------------------------------- */
RET(ChoosePixelFormat, 1)
RET(SetPixelFormat, 1)
API(DescribePixelFormat) {
    uint32_t p = ARG(3);
    if (p) {
        memset(HOST(p), 0, 40);
        wr16(p, 40); wr16(p + 2, 1); wr32(p + 4, 0x25);
        wr8(p + 9, 32); wr8(p + 16, 8); wr8(p + 23, 24);
    }
    return 1;
}
RET(wglMakeCurrent, 1)
RET(wglDeleteContext, 1)
API(wglGetProcAddress) {
    const char *n = GSTR(ARG(0));
    uint32_t t = import_token(n);
    plat_log("GL extension %s: %s", n, t ? "provided" : "not available");
    return t;
}
API(glGetString) {
    static uint32_t s[4];
    static const char *const v[4] = {"summoner-vita", "vitaGL stand-in", "1.1.0", "GL_ARB_multitexture"};
    uint32_t i = ARG(0) - 0x1F00;
    if (i > 3) return 0;
    if (!s[i]) s[i] = guest_string(v[i]);
    return s[i];
}
API(glGetIntegerv) {
    uint32_t q = ARG(0);      /* max texture size, max texture units */
    wr32(ARG(1), q == 0x0D33 ? 1024u : q == 0x84E2 ? 2u : 0u);
    return 0;
}
/* ---- sound, input devices, video: report "not available" --------------- */
RET(DirectDrawEnumerateA, 0)
RET(DirectInputCreateA, E_FAIL)
API(timeGetTime) { (void)c; return (uint32_t)(plat_us() / 1000); }
RET(timeBeginPeriod, 0)
RET(timeEndPeriod, 0)
API(BinkOpen) {
    const char *path = GSTR(ARG(0));
#ifdef MOVIES
    int skipped = !movie_play(path);
    /* The game itself only goes on to the logo of EAX sound on a PC with such a sound card; here it always comes.
     * One press skips both: a second one could land on the title screen, where Start quits the game. */
    if (!skipped && strstr(path, "vlogo.bik") && !rd8(0x2f798b4u)) movie_play("eaxlogo.bik");
#else
    plat_log("video skipped: %s", path);
#endif
    return 0;       /* the movie is over: the game leaves out its own loop */
}
RET(BinkSetSoundSystem, 0)
RET(BinkOpenDirectSound, 0)

#define E(name) {#name, api_##name}
const Api g_api_user[] = {
    E(wsprintfA), E(wvsprintfA), E(MessageBoxA), E(FindWindowA), E(EnumWindows), E(RegisterClassExA),
    E(CreateWindowExA), E(DefWindowProcA), E(LoadIconA), E(LoadCursorA), E(ShowCursor), E(ClipCursor),
    E(ShowWindow), E(SetForegroundWindow), E(SetActiveWindow), E(SetWindowPos), E(SetWindowLongA),
    E(SetWindowTextA), E(GetWindowTextA), E(AdjustWindowRect), E(GetClientRect), E(ClientToScreen),
    E(ScreenToClient), E(GetSystemMetrics), E(SystemParametersInfoA), E(PeekMessageA),
    E(TranslateMessage), E(DispatchMessageA), E(PostMessageA), E(PostQuitMessage), E(GetMessageTime),
    E(GetCursorPos), E(SetCursorPos), E(GetKeyboardState), E(SetKeyboardState), E(OpenClipboard),
    E(CloseClipboard), E(GetClipboardData), E(GetDC), E(ReleaseDC), E(ShellExecuteA),
    E(CoInitialize), E(CoUninitialize),
    E(ChoosePixelFormat), E(SetPixelFormat), E(DescribePixelFormat), E(wglMakeCurrent),
    E(wglDeleteContext), E(wglGetProcAddress), E(glGetString), E(glGetIntegerv),
    E(DirectDrawEnumerateA), E(DirectInputCreateA), 
    E(timeGetTime), E(timeBeginPeriod), E(timeEndPeriod),
    E(BinkOpen), E(BinkSetSoundSystem), E(BinkOpenDirectSound),
    {0, 0}
};
