// n3ds.c: the engine interface (game/include/sdlhelp.h) on the Nintendo 3DS: libctru for
// input, time and files, citro2d/citro3d for drawing. Replaces WarbladeSR's sdl.c.
//
// Drawing: the game draws in 800x600 coordinates into an off-screen 640x480 picture (the
// canvas, a view transform of 0.8). Each frame the canvas is drawn onto the top screen in its
// 800x240 high-resolution mode; the graphics chip averages every two canvas lines into one,
// so thin lines and text survive the squeeze. Pictures are stored shrunk (TEX_SCALE) when
// large, but report their original size, so the game's maths and .hma collision masks are
// unchanged. The canvas is never cleared unless the game asks, so the picture persists
// between frames, as PTK's back buffer did.
#include <3ds.h>
#include <citro2d.h>
#include <errno.h>
#include <stdarg.h>
#include <math.h>
#include <stdio.h>
#include "io.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include "sdlhelp.h"
#include "picture.h"
#include "filecache.h"

// The game's 800x600 is drawn to a canvas, then shown on the top screen. Its width matches
// the screen's pixels so nothing is resampled sideways: 800 wide when stretched across the
// 800x240 wide-mode screen, 640 when not. 480 high halves exactly to 240 (two rows average).
#define RENDER_SCALE_Y 0.8f
#define CANVAS_H     480
static int s_canvasW = 800;             // for the frame being drawn
#define CANVAS_W     s_canvasW
#define TEX_SCALE    0.6f           // large pictures are stored at this size
#define KEEP_FULL_PX 32768          // pictures up to this many pixels keep every pixel
#define GAME_DIR     "sdmc:/3ds/warblade"
#define GAME_DIR_FS  "/3ds/warblade"      // the same, for the system's own file calls
#define CACHE_FILE   GAME_DIR_FS "/cache.pak"   // converted pictures and sounds (filecache.c)
#define DISPLAY_CFG  GAME_DIR "/display.cfg"
#define CACHE_MAGIC  0x33424357u    /* "WCB3" */
#define CACHE_VER    3

// Bigger than the defaults: the game draws thousands of sprites a frame.
#define MAX_OBJECTS  16384
#define CMDBUF_SIZE  (C3D_DEFAULT_CMDBUF_SIZE * 4)

// Linear (GPU-visible) memory for textures; the rest of the program's memory is the normal heap.
// Our own version of libctru's start-up heap setup: libctru stops with a "panic" when the
// fixed sizes don't fit, which is what an Old 3DS / 2DS (about 56 MB for the program, not
// 124 MB) showed at start. Here the linear heap shrinks to fit, and main() explains instead.
#define LINEAR_WANTED  (80u << 20)          // what the game is made and tested with
#define HEAP_MIN       (16u << 20)          // normal heap kept at the least
#define MEM_NEEDED     (LINEAR_WANTED + HEAP_MIN)  // below: "needs a New 3DS" (New 3DS: ~120 MB)
static u32 s_memTotal;                      // memory left for the heaps, for that check
static u32 s_memMax, s_memUsed;             // the program's memory limit / used before the heaps

extern char *fake_heap_start, *fake_heap_end;
u32 __ctru_heap, __ctru_heap_size, __ctru_linear_heap, __ctru_linear_heap_size;

void __system_allocateHeaps(void)
{
    Handle reslimit = 0;
    s64 maxCommit = 0, currentCommit = 0;
    ResourceLimitType type = RESLIMIT_COMMIT;
    u32 remaining;

    if (R_FAILED(svcGetResourceLimit(&reslimit, CUR_PROCESS_HANDLE)))
        svcBreak(USERBREAK_PANIC);
    svcGetResourceLimitLimitValues(&maxCommit, reslimit, &type, 1);
    svcGetResourceLimitCurrentValues(&currentCommit, reslimit, &type, 1);
    svcCloseHandle(reslimit);
    remaining = (u32)(maxCommit - currentCommit) & ~0xFFFu;
    s_memTotal = remaining;
    s_memMax = (u32)maxCommit;
    s_memUsed = (u32)currentCommit;

    __ctru_linear_heap_size = LINEAR_WANTED;
    if (remaining < LINEAR_WANTED + HEAP_MIN)
        __ctru_linear_heap_size = remaining > 2 * HEAP_MIN ? (remaining - HEAP_MIN) & ~0xFFFu
                                                           : (remaining / 2) & ~0xFFFu;
    __ctru_heap_size = remaining - __ctru_linear_heap_size;
    if (__ctru_heap_size > OS_HEAP_AREA_END - OS_HEAP_AREA_BEGIN) {
        __ctru_linear_heap_size += __ctru_heap_size - (OS_HEAP_AREA_END - OS_HEAP_AREA_BEGIN);
        __ctru_heap_size = OS_HEAP_AREA_END - OS_HEAP_AREA_BEGIN;
    }
    if (R_FAILED(svcControlMemory(&__ctru_heap, OS_HEAP_AREA_BEGIN, 0, __ctru_heap_size,
                                  MEMOP_ALLOC, MEMPERM_READ | MEMPERM_WRITE)) ||
        R_FAILED(svcControlMemory(&__ctru_linear_heap, 0, 0, __ctru_linear_heap_size,
                                  MEMOP_ALLOC_LINEAR, MEMPERM_READ | MEMPERM_WRITE)))
        svcBreak(USERBREAK_PANIC);
    mappableInit(OS_MAP_AREA_BEGIN, OS_MAP_AREA_END);
    fake_heap_start = (char *)__ctru_heap;
    fake_heap_end = fake_heap_start + __ctru_heap_size;
}

// Too little memory (Old 3DS / 2DS, or the 3dsx started without the full memory): say so in the
// system's error window instead of failing somewhere later. Holding L at start tries anyway.
static bool EnoughMemory(bool isNew)
{
    char msg[1024];
    errorConf err;

    hidScanInput();
    if (s_memTotal >= MEM_NEEDED || (hidKeysHeld() & KEY_L))
        return true;
    snprintf(msg, sizeof(msg),
             "Warblade for 3DS needs a New Nintendo 3DS, New 3DS XL or New 2DS XL: it "
             "got %lu MB of memory and needs about %u MB.\n\n%s"
             "To try anyway (it may run out of memory or run slowly), hold L while starting it.\n\n"
             "Details: %s, memory mode %lu, region %lu MB, limit %lu MB, in use %lu MB.",
             (unsigned long)(s_memTotal >> 20), MEM_NEEDED >> 20,
             isNew ? "Luma3DS: hold SELECT while powering on and set \"New 3DS CPU\" to "
                     "\"Clock+L2\". With it off, some setups start Warblade with the original "
                     "3DS memory. (.3dsx: start the Homebrew Launcher through a game.)\n\n"
                   : "This looks like an original 3DS / 2DS, which has less memory and a "
                     "slower processor.\n\n",
             isNew ? "New 3DS" : "original 3DS", (unsigned long)osGetApplicationMemType(),
             (unsigned long)(OS_KernelConfig->memregion_sz[0] >> 20),
             (unsigned long)(s_memMax >> 20), (unsigned long)(s_memUsed >> 20));
    errorInit(&err, ERROR_TEXT_WORD_WRAP, CFG_LANGUAGE_EN);
    errorText(&err, msg);
    errorDisp(&err);
    return false;
}

// The main thread's stack (default 32 KB). The MP3 decoder alone wants about 16 KB of it.
u32 __stacksize__ = 1024 * 1024;

static C3D_RenderTarget *s_top;
static C3D_RenderTarget *s_canvasTarget;
static C3D_RenderTarget *s_bottom;
static C2D_TextBuf s_textBuf;
static bool     s_showLog;          // log overlay on the bottom screen (L+R, or the panel)
static bool     s_logAutoHide;      // hide it at the next button press
static char     s_speedLine[2][64];

#define LOG_LINES 22
#define LOG_WIDTH 52
static char     s_log[LOG_LINES][LOG_WIDTH];
static int      s_logNext;          // ring buffer index of the next line
static int      s_logCol;           // characters already on the current line
static C3D_Tex  s_canvasTex;
static bool     s_quit;
static unsigned s_frame;
static u32      s_clearColor = 0xFF000000;
static int      s_blend = -1;
static u32      s_held;
static int      s_mouseX = 400, s_mouseY = 300;
static bool     s_touching;
static unsigned s_touchAge;         // frames the screen has been touched
static bool     s_frameOpen;
static bool     s_stretch = true;   // fill the whole 5:3 screen (R+SELECT toggles)
static bool     s_flipped;          // canvas shown upside down (settings panel)
// Game picture on the bottom screen: 0 automatic (menus, shop, Memory Station...), 1 always,
// 2 never (set in the settings panel). When the bottom screen is blank its light is off.
static int      s_mirrorMode;
static bool     s_mirror;           // showing it this frame
static int      s_backlight = -1;   // bottom backlight state: -1 unknown, 0 off, 1 on
static u64      s_toastUntil;       // "Bottom screen: ..." message shown until then
extern int      g_state;
extern int      g_lives;            // in the shop: saves left
bool            AnyWindowActive(void);
static bool     s_aFromMenu;        // A was pressed on a menu window: it isn't fire until let go

// Trainer (game/src/core/trainer.c), opened with ZR on the bottom screen.
int  TrainerCount(void);
const char *TrainerLabel(int i, char *buf, int size);
bool TrainerIsToggleOn(int i);
void TrainerActivate(int i);
void TrainerTick(void);
static bool     s_trainerOpen;
static u64      s_lastFlipMs;       // when the last frame was shown
static u64      s_lastBusyMs;       // when the loading readout was last drawn
static int      s_tapX = -1, s_tapY = -1;   // a tap on the trainer, handled at the next flip
static int      s_flashItem = -1;           // button shown pressed
static u64      s_flashUntil;
static bool     s_bottomDirty = true;   // bottom screen needs one more redraw

// Settings panel on the bottom screen: ZL, or a tap on the dark bottom screen, opens it.
static bool     s_panelOpen;
static int      s_panelTapX = -1, s_panelTapY = -1;    // a tap on it, handled at the next flip
static int      s_panelFlash = -1;          // button shown pressed
static u64      s_panelFlashUntil;
static u64      s_panelLastUse;             // it closes by itself after a while unused
static bool     s_touchBlocked;             // this touch opened or closed the panel: not the game's
static bool     s_seenMenu;                 // the game has shown a touch screen (its menus)
static bool     s_panelIntroDone;           // the panel has been shown once after the menus
// Progress card on the bottom screen while pictures and sounds are prepared (first start).
static unsigned s_cardFrame = ~0u;          // the frame it belongs to
static char     s_cardTitle[64];
static int      s_cardDone, s_cardTotal;
static unsigned s_draws, s_blendSwitches;   // per frame, for the speed readout
static bool     s_wide;             // top screen in 800x240 mode

// On-screen keyboard (PortTextEntry). It can't open mid-frame, so a request waits for SysFlip.
static const void *s_textField;     // the text box last seen
static unsigned s_textFrame = ~0u;  // frame it was last seen
static bool     s_xPressed;         // X pressed since the last frame
static bool     s_kbPending, s_kbDone, s_kbOk, s_kbMasked;
static int      s_kbMax;
static char     s_kbBuf[260];
static bool     s_waitRelease;      // ignore buttons until all are let go

void PortLog(const char *fmt, ...);
void PortTrace(const char *fmt, ...);
void AudioTick(void);
void AudioOnSystemExit(void);
static void PrecacheAll(void);
static bool LiveHas(const struct Image *img);
void AudioPrecacheAll(void);
static void SetBlend(int mode);

// ---------------------------------------------------------------------------------------------
// Window, frame and events
// ---------------------------------------------------------------------------------------------

static void LoadDisplayCfg(void)
{
    FILE *f = fopen(DISPLAY_CFG, "rb");
    if (f) {
        int st = fgetc(f), fl = fgetc(f), mi = fgetc(f);
        if (st == '0' || st == '1') s_stretch = st == '1';
        if (fl == '0' || fl == '1') s_flipped = fl == '1';
        if (mi >= '0' && mi <= '2') s_mirrorMode = mi - '0';
        fclose(f);
    }
}

static void SaveDisplayCfg(void)
{
    FILE *f = fopen(DISPLAY_CFG, "wb");
    if (f) {
        fputc(s_stretch ? '1' : '0', f);
        fputc(s_flipped ? '1' : '0', f);
        fputc('0' + s_mirrorMode, f);
        fclose(f);
    }
}

// Bottom screen light. The LCD service is opened only for the call: it allows very few
// connections, and the HOME Menu, which needs one, hung while the game kept one open.
static void BottomLight(bool on)
{
    if (R_FAILED(gspLcdInit()))
        return;
    if (on)
        GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTTOM);
    else
        GSPLCD_PowerOffBacklight(GSPLCD_SCREEN_BOTTOM);
    gspLcdExit();
}

// Loading times from the cache (0 = pictures, 1 = sounds), logged after a long load.
LoadStats g_loadStats[3];
static LoadStats s_statsAtFlip[3];     // as they were at the last frame

unsigned long long PortMillis(void) { return osGetTime(); }
unsigned PortRandomSeed(void) { u64 t = svcGetSystemTick(); return (unsigned)(t ^ (t >> 32)); }

static u64 s_prof[PROF_COUNT], s_profAtFlip[PROF_COUNT];
void PortProf(int what, unsigned long long ms)
{
    if (what >= 0 && what < PROF_COUNT)
        s_prof[what] += ms;
}

// A frame that took long without being a loading screen (a hiccup in play): what it spent on.
static void ReportPause(u64 ms)
{
    static const char *const names[3] = { "pictures", "sounds", "files" };
    char line[400];
    int n = 0, i;

    n += snprintf(line + n, sizeof(line) - n, "Pause %.2f s (screen %d):", ms / 1000.0, g_state);
    for (i = 0; i < 3 && n < (int)sizeof(line); i++) {
        unsigned long c = g_loadStats[i].count - s_statsAtFlip[i].count;
        u64 t = g_loadStats[i].openMs + g_loadStats[i].readMs - s_statsAtFlip[i].openMs - s_statsAtFlip[i].readMs;
        if (c || t)
            n += snprintf(line + n, sizeof(line) - n, " %s %lu %.2f s,", names[i], c, t / 1000.0);
    }
    {
        static const char *const prof[PROF_COUNT] = {
            "all pictures", "archive", "music", "sound loads", "level start", "level data",
            "level packing", "game save", "game music" };
        for (i = 0; i < PROF_COUNT && n < (int)sizeof(line); i++) {
            u64 t = s_prof[i] - s_profAtFlip[i];
            if (t >= 20)
                n += snprintf(line + n, sizeof(line) - n, " %s %.2f s,", prof[i], t / 1000.0);
        }
    }
    if (n < (int)sizeof(line))
        snprintf(line + n, sizeof(line) - n, "\n");
    PortLog("%s", line);
}

static u64 s_startMs;

static void ReportLoad(void)
{
    static u32 reported;
    int i;

    if (g_loadStats[0].count + g_loadStats[1].count == reported)
        return;
    if (reported == 0)
        PortLog("Start-up: %.1f s\n", (osGetTime() - s_startMs) / 1000.0);
    reported = g_loadStats[0].count + g_loadStats[1].count;
    FcFlush();
    for (i = 0; i < 2; i++)
        PortLog("%s: %lu, %.1f MB, finding %.1f s, reading %.1f s\n", i ? "Sounds" : "Pictures",
                (unsigned long)g_loadStats[i].count, g_loadStats[i].bytes / 1048576.0,
                g_loadStats[i].openMs / 1000.0, g_loadStats[i].readMs / 1000.0);
}

static void SetView(void)
{
    C2D_ViewReset();
    C2D_ViewScale(s_canvasW / 800.0f, RENDER_SCALE_Y);
}

static void BeginFrame(void)
{
    C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
    C2D_SceneBegin(s_canvasTarget);
    if (s_canvasW != (s_stretch ? 800 : 640)) {     // stretch toggled: new width, start clean
        s_canvasW = s_stretch ? 800 : 640;
        C2D_TargetClear(s_canvasTarget, 0xFF000000);
    }
    // Sprites overlap at the same depth; no depth buffer needed.
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    s_blend = -1;
    SetView();
    s_frameOpen = true;
}

void SysInit(void)
{
    C3D_Init(CMDBUF_SIZE);
    C2D_Init(MAX_OBJECTS);
    C2D_Prepare();
    C2D_SetTintMode(C2D_TintMult);
    s_top = C2D_CreateScreenTarget(GFX_TOP, GFX_LEFT);
    s_bottom = C2D_CreateScreenTarget(GFX_BOTTOM, GFX_LEFT);
    s_textBuf = C2D_TextBufNew(4096);
    if (!C3D_TexInitVRAM(&s_canvasTex, 1024, 512, GPU_RGBA8))
        PortLog("ERROR: no video memory for the canvas\n");
    C3D_TexSetFilter(&s_canvasTex, GPU_LINEAR, GPU_LINEAR);
    C3D_TexSetWrap(&s_canvasTex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    s_canvasTarget = C3D_RenderTargetCreateFromTex(&s_canvasTex, GPU_TEXFACE_2D, 0, -1);
    LoadDisplayCfg();
    BeginFrame();
    C2D_TargetClear(s_canvasTarget, s_clearColor);
}

bool SysCreateWindow(int w, int h, bool windowed, const char *title, const char *renderDriver)
{
    (void)w; (void)h; (void)windowed; (void)title; (void)renderDriver;
    return s_canvasTarget != NULL;
}

const char *SysRendererName(void) { return "citro2d"; }
void SysDestroyWindow(void) {}
bool SysHasWindow(void) { return s_canvasTarget != NULL; }
void SysTerminate(void) { s_quit = true; }
static bool s_aptExit;          // the system asked the game to close (HOME > Close)
bool SysQuitRequested(void) { return s_quit; }

// Reads the buttons and touch screen. Called on every key check too: the game waits for
// keys to be released in tight loops, as the PC version could.
static void PollInput(void)
{
    touchPosition touch;
    u32 down;

    hidScanInput();
    s_held = hidKeysHeld();
    down = hidKeysDown();
    if (s_waitRelease) {            // after the keyboard: its OK press mustn't reach the game
        if (s_held == 0)
            s_waitRelease = false;
        s_held = 0;
        down = 0;
    }
    if (down & KEY_X)
        s_xPressed = true;
    // A is both Enter and fire. Pressed on a menu window (pause/quit dialog...) it only
    // confirms; otherwise, still held on the next screen, the game reads it as fire and skips
    // ahead (Retire went straight back into the game, Quit started a new one).
    if (down & KEY_A)
        s_aFromMenu = g_state == 0 || AnyWindowActive();
    if (!(s_held & KEY_A))
        s_aFromMenu = false;
    if ((down & KEY_SELECT) && (s_held & KEY_R)) {
        s_stretch = !s_stretch;
        SaveDisplayCfg();
    }
    // (No L+SELECT for flipping any more: it is part of the Rosalina menu combo, L+Down+SELECT,
    // so opening Rosalina flipped the picture. Flip is in the settings panel.)
    if (down & KEY_ZR) {
        s_trainerOpen = !s_trainerOpen;
        if (s_trainerOpen)
            s_panelOpen = false;
        s_bottomDirty = true;
    }
    if (down & KEY_ZL) {
        s_panelOpen = !s_panelOpen;
        if (s_panelOpen) {
            s_trainerOpen = false;
            s_panelLastUse = osGetTime();
        }
        s_bottomDirty = true;
    }
    // The touch screen belongs to the panel while it is open; a tap on the dark bottom screen
    // (nothing of the game's shown there) opens it. Such a touch never reaches the game.
    if (!(s_held & KEY_TOUCH))
        s_touchBlocked = false;
    if (s_panelOpen) {
        if (down & KEY_TOUCH) {
            hidTouchRead(&touch);
            s_panelTapX = touch.px;
            s_panelTapY = touch.py;
        }
        s_held &= ~KEY_TOUCH;
    } else if ((down & KEY_TOUCH) && !s_trainerOpen && !s_mirror) {
        s_panelOpen = true;
        s_panelLastUse = osGetTime();
        s_touchBlocked = true;
        s_bottomDirty = true;
    }
    if (s_touchBlocked)
        s_held &= ~KEY_TOUCH;
    if (s_trainerOpen) {            // the touch screen belongs to the trainer
        if (down & KEY_TOUCH) {
            hidTouchRead(&touch);
            s_tapX = touch.px;
            s_tapY = touch.py;
        }
        s_held &= ~KEY_TOUCH;
    }
    if ((down & (KEY_L | KEY_R)) && (s_held & KEY_L) && (s_held & KEY_R)) {
        s_showLog = !s_showLog;
        s_logAutoHide = false;
        s_bottomDirty = true;
    } else if (s_logAutoHide && (down & ~(KEY_L | KEY_R | KEY_TOUCH))) {
        s_showLog = false;
        s_logAutoHide = false;
        s_bottomDirty = true;
    }
    s_touching = (s_held & KEY_TOUCH) != 0;
    if (s_touching && !s_waitRelease) {
        hidTouchRead(&touch);
        s_mouseX = touch.px * 800 / 320;
        s_mouseY = touch.py * 600 / 240;
    }
}

// System events (HOME, sleep, close) are handled only between frames, in SysFlip: when HOME
// is pressed the graphics library waits for the current frame to finish, so a frame must not
// be open. The game also calls this at the end of its loop, when the next frame has already
// begun, so here it only reads the buttons.
#define TOP_TRANSFER_FLAGS \
    (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) | \
     GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) | \
     GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))
static C3D_RenderTarget *s_top400;
static C2D_Image CanvasImage(void);

// The HOME menu takes its picture of the game straight from the screen and hung when that
// was in 800x240 mode (the keyboard applet, whose picture libctru takes, was fine). So before
// HOME the top screen goes back to normal 400x240 mode, showing the game, for a few frames.
static void LeaveWideMode(void)
{
    C2D_Image image;

    if (!s_wide || !gfxIsWide())
        return;
    if (!s_top400)
        s_top400 = C3D_RenderTargetCreate(GSP_SCREEN_WIDTH, GSP_SCREEN_HEIGHT_TOP, GPU_RB_RGBA8,
                                          GPU_RB_DEPTH16);
    gfxSetWide(false);
    if (!s_top400)
        return;
    C3D_RenderTargetSetOutput(s_top400, GFX_TOP, GFX_LEFT, TOP_TRANSFER_FLAGS);
    image = CanvasImage();
    C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
    C2D_SceneBegin(s_top400);
    C2D_TargetClear(s_top400, 0xFF000000);
    C2D_ViewReset();
    s_blend = -1;
    SetBlend(5);
    if (s_stretch)
        C2D_DrawImageAt(image, 0, 0, 0.5f, NULL, 400.0f / CANVAS_W, 240.0f / CANVAS_H);
    else
        C2D_DrawImageAt(image, 40, 0, 0.5f, NULL, 320.0f / CANVAS_W, 240.0f / CANVAS_H);
    C3D_FrameEnd(0);
    gspWaitForVBlank();
    gspWaitForVBlank();
    gspWaitForVBlank();
}

static void EnterWideMode(void)
{
    if (!s_wide || gfxIsWide())
        return;
    gfxSetWide(true);
    C3D_RenderTargetSetOutput(s_top, GFX_TOP, GFX_LEFT, TOP_TRANSFER_FLAGS);
}

static void HandleSystem(void)
{
    bool home = aptShouldJumpToHome();
    if (home) {
        PortTrace("HOME: leaving wide mode");
        LeaveWideMode();
        if (s_backlight != 1) {         // the HOME Menu expects both screens lit
            BottomLight(true);
            s_backlight = 1;
        }
        PortTrace("HOME: entering aptMainLoop");
    }
    if (!aptMainLoop() && !s_aptExit) {
        s_quit = s_aptExit = true;
        PortTrace("exit: the system asked the game to close");
        AudioOnSystemExit();
    }
    if (home) {
        PortTrace("HOME: back from aptMainLoop (quit=%d)", s_quit);
        if (!s_aptExit)
            EnterWideMode();
    }
    PollInput();
}

void SysProcessEvents(void)
{
    PollInput();
}

// Images freed this frame are kept until the GPU can no longer be using them.
static void ReleaseFreed(bool all);

// Screens where the touch screen is used: menus, pause, shop, Memory Station, names.
static bool AutoMirror(void)
{
    switch (g_state) {
    case 0:     // paused (quit/profile windows)
    case 5:     // title / main menu
    case 6:     // hiscore table
    case 7:     // tally screen
    case 9:     // shop
    case 11:    // Memory Station
    case 15:    // entering a hiscore name
    case 20:    // rank popup before the shop
    case 23:    // input configuration
        return true;
    default:
        return false;
    }
}

// Trainer layout: two columns of buttons.
#define TR_COLS 2
#define TR_BTN_W 152
#define TR_BTN_H 32
#define TR_GAP 6

static void TrainerButtonRect(int i, float *x, float *y)
{
    *x = TR_GAP + (i % TR_COLS) * (TR_BTN_W + TR_GAP);
    *y = 4 + (i / TR_COLS) * (TR_BTN_H + 4);
}

static void DrawTrainer(void)
{
    int i, n = TrainerCount();
    char buf[64];
    C2D_Text text;

    SetBlend(1);
    C2D_DrawRectSolid(0, 0, 0.5f, 320, 240, C2D_Color32(8, 10, 30, 235));
    C2D_TextBufClear(s_textBuf);
    for (i = 0; i < n; i++) {
        float x, y;
        bool pressed = i == s_flashItem && osGetTime() < s_flashUntil;
        u32 fill = pressed ? C2D_Color32(220, 140, 30, 255)
                 : TrainerIsToggleOn(i) ? C2D_Color32(40, 120, 60, 255) : C2D_Color32(40, 50, 90, 255);

        TrainerButtonRect(i, &x, &y);
        C2D_DrawRectSolid(x, y, 0.5f, TR_BTN_W, TR_BTN_H, C2D_Color32(110, 130, 190, 255));
        C2D_DrawRectSolid(x + 1, y + 1, 0.5f, TR_BTN_W - 2, TR_BTN_H - 2, fill);
        C2D_TextParse(&text, s_textBuf, TrainerLabel(i, buf, sizeof(buf)));
        C2D_TextOptimize(&text);
        C2D_DrawText(&text, C2D_WithColor | C2D_AlignCenter, x + TR_BTN_W / 2, y + 8, 0.5f,
                     0.5f, 0.5f, 0xFFFFFFFF);
    }
    C2D_TextParse(&text, s_textBuf, "TRAINER   (ZR: close)");
    C2D_TextOptimize(&text);
    C2D_DrawText(&text, C2D_WithColor | C2D_AlignCenter, 160, 222, 0.5f, 0.5f, 0.5f, 0xFF8090C0);
}

// Applies a tap on the trainer, then the trainer's per-frame effects.
static void TrainerFrame(void)
{
    int i, n = TrainerCount();

    if (s_tapX >= 0) {
        for (i = 0; i < n; i++) {
            float x, y;
            TrainerButtonRect(i, &x, &y);
            if (s_tapX >= x && s_tapX < x + TR_BTN_W && s_tapY >= y && s_tapY < y + TR_BTN_H) {
                TrainerActivate(i);
                s_flashItem = i;
                s_flashUntil = osGetTime() + 150;
            }
        }
        s_tapX = s_tapY = -1;
    }
    TrainerTick();
}

// ---- Settings panel ----
enum { PB_DEBUG, PB_TRAINER, PB_PICTURE, PB_FLIP, PB_BOTTOM, PB_CLOSE, PB_COUNT };
#define PB_W 148
#define PB_H 50
#define PANEL_IDLE_MS 12000

static void PanelButtonRect(int i, float *x, float *y)
{
    *x = 8 + (i % 2) * (PB_W + 8);
    *y = 36 + (i / 2) * (PB_H + 8);
}

// A rectangle with its corners cut by `r` pixels: rounded enough at this size.
static void RoundRect(float x, float y, float w, float h, float r, u32 color)
{
    C2D_DrawRectSolid(x + r, y, 0.5f, w - 2 * r, h, color);
    C2D_DrawRectSolid(x, y + r, 0.5f, r, h - 2 * r, color);
    C2D_DrawRectSolid(x + w - r, y + r, 0.5f, r, h - 2 * r, color);
    if (r >= 2) {
        C2D_DrawRectSolid(x + 1, y + 1, 0.5f, r - 1, r - 1, color);
        C2D_DrawRectSolid(x + w - r, y + 1, 0.5f, r - 1, r - 1, color);
        C2D_DrawRectSolid(x + 1, y + h - r, 0.5f, r - 1, r - 1, color);
        C2D_DrawRectSolid(x + w - r, y + h - r, 0.5f, r - 1, r - 1, color);
    }
}

static void PanelText(const char *str, float x, float y, float size, u32 color, u32 flags)
{
    C2D_Text text;
    C2D_TextParse(&text, s_textBuf, str);
    C2D_TextOptimize(&text);
    C2D_DrawText(&text, C2D_WithColor | flags, x, y, 0.5f, size, size, color);
}

// The look of the panel, for the start-up screens: header, then a card with a title, a line
// and a progress bar (progress < 0: a sliding bar, for waits of unknown length).
static void DrawBottomCard(const char *title, const char *detail, float progress)
{
    float x = 20, y = 70, w = 280, h = 110;

    SetBlend(1);
    C2D_TextBufClear(s_textBuf);
    C2D_DrawRectangle(0, 0, 0.5f, 320, 240, C2D_Color32(20, 24, 54, 255), C2D_Color32(20, 24, 54, 255),
                      C2D_Color32(5, 6, 16, 255), C2D_Color32(5, 6, 16, 255));
    C2D_DrawRectSolid(0, 0, 0.5f, 320, 26, C2D_Color32(30, 34, 76, 255));
    C2D_DrawRectangle(0, 26, 0.5f, 320, 2, C2D_Color32(255, 70, 40, 255), C2D_Color32(255, 170, 40, 255),
                      C2D_Color32(255, 70, 40, 255), C2D_Color32(255, 170, 40, 255));
    PanelText("WARBLADE", 10, 5, 0.6f, C2D_Color32(255, 160, 70, 255), 0);
    RoundRect(x, y, w, h, 4, C2D_Color32(84, 98, 168, 255));
    RoundRect(x + 1, y + 1, w - 2, h - 2, 3, C2D_Color32(36, 44, 92, 255));
    PanelText(title, 160, y + 14, 0.6f, C2D_Color32(240, 242, 255, 255), C2D_AlignCenter);
    if (detail && detail[0])
        PanelText(detail, 160, y + 42, 0.45f, C2D_Color32(160, 166, 196, 255), C2D_AlignCenter);
    RoundRect(x + 20, y + 76, w - 40, 12, 3, C2D_Color32(14, 18, 40, 255));
    if (progress >= 0) {
        float fill = (w - 44) * (progress > 1 ? 1 : progress);
        if (fill >= 4)
            C2D_DrawRectangle(x + 22, y + 78, 0.5f, fill, 8, C2D_Color32(255, 90, 40, 255),
                              C2D_Color32(255, 170, 40, 255), C2D_Color32(255, 90, 40, 255),
                              C2D_Color32(255, 170, 40, 255));
    } else {
        float t = (osGetTime() % 1200) / 1200.0f, bw = 60;
        C2D_DrawRectSolid(x + 22 + t * (w - 44 - bw), y + 78, 0.5f, bw, 8, C2D_Color32(255, 140, 40, 255));
    }
    PanelText("ZL: settings panel, any time", 160, 218, 0.4f, C2D_Color32(120, 128, 170, 255), C2D_AlignCenter);
}

static void DrawPanel(void)
{
    static const char *const bottomNames[3] = { "Automatic", "Always on", "Off" };
    static u8 battery = 5, charging;
    static unsigned batteryFrame = ~0u;
    char clock[16];
    time_t now = time(NULL);
    struct tm *tm = gmtime(&now);
    int i;

    if (batteryFrame == ~0u || s_frame - batteryFrame > 60) {     // about once a second
        PTMU_GetBatteryLevel(&battery);
        PTMU_GetBatteryChargeState(&charging);
        batteryFrame = s_frame;
    }
    SetBlend(1);
    C2D_TextBufClear(s_textBuf);
    C2D_DrawRectangle(0, 0, 0.5f, 320, 240, C2D_Color32(20, 24, 54, 255), C2D_Color32(20, 24, 54, 255),
                      C2D_Color32(5, 6, 16, 255), C2D_Color32(5, 6, 16, 255));
    // Header: title, clock, battery.
    C2D_DrawRectSolid(0, 0, 0.5f, 320, 26, C2D_Color32(30, 34, 76, 255));
    C2D_DrawRectangle(0, 26, 0.5f, 320, 2, C2D_Color32(255, 70, 40, 255), C2D_Color32(255, 170, 40, 255),
                      C2D_Color32(255, 70, 40, 255), C2D_Color32(255, 170, 40, 255));
    PanelText("WARBLADE", 10, 5, 0.6f, C2D_Color32(255, 160, 70, 255), 0);
    if (tm) {
        snprintf(clock, sizeof(clock), "%02d:%02d", tm->tm_hour, tm->tm_min);
        PanelText(clock, 254, 6, 0.5f, C2D_Color32(210, 215, 235, 255), C2D_AlignRight);
    }
    {
        float bx = 266, by = 8;
        u32 col = battery <= 1 && !charging ? C2D_Color32(240, 70, 50, 255) : C2D_Color32(110, 220, 120, 255);
        int b;
        C2D_DrawRectSolid(bx, by, 0.5f, 26, 12, C2D_Color32(200, 205, 225, 255));
        C2D_DrawRectSolid(bx + 1, by + 1, 0.5f, 24, 10, C2D_Color32(30, 34, 76, 255));
        C2D_DrawRectSolid(bx + 26, by + 3, 0.5f, 2, 6, C2D_Color32(200, 205, 225, 255));
        for (b = 0; b < battery && b < 5; b++)
            C2D_DrawRectSolid(bx + 2 + b * 4.6f, by + 2, 0.5f, 3.6f, 8, col);
        if (charging)
            PanelText("+", bx + 33, by - 3, 0.55f, C2D_Color32(255, 220, 90, 255), 0);
    }
    // Buttons: name, and the setting's state under it.
    for (i = 0; i < PB_COUNT; i++) {
        const char *name = "", *state = "";
        bool on = false, pressed = i == s_panelFlash && osGetTime() < s_panelFlashUntil;
        float x, y;

        switch (i) {
        case PB_DEBUG:   name = "Debug info";    state = s_showLog ? "On" : "Off"; on = s_showLog; break;
        case PB_TRAINER: name = "Trainer";       state = "Cheats  (ZR)"; break;
        case PB_PICTURE: name = "Picture";       state = s_stretch ? "Full width" : "4:3"; on = s_stretch; break;
        case PB_FLIP:    name = "Flip picture";  state = s_flipped ? "Upside down" : "Normal"; on = s_flipped; break;
        case PB_BOTTOM:  name = "Bottom screen"; state = bottomNames[s_mirrorMode % 3]; on = s_mirrorMode != 2; break;
        case PB_CLOSE:   name = "Close";         state = "ZL"; break;
        }
        PanelButtonRect(i, &x, &y);
        RoundRect(x, y, PB_W, PB_H, 4, pressed ? C2D_Color32(255, 190, 90, 255) : C2D_Color32(84, 98, 168, 255));
        RoundRect(x + 1, y + 1, PB_W - 2, PB_H - 2, 3,
                  pressed ? C2D_Color32(230, 130, 40, 255) : C2D_Color32(36, 44, 92, 255));
        C2D_DrawRectSolid(x + 4, y + 2, 0.5f, PB_W - 8, 1, C2D_Color32(120, 136, 210, 120));   // highlight
        if (i != PB_TRAINER && i != PB_CLOSE)
            C2D_DrawRectSolid(x + 10, y + 32, 0.5f, 6, 6, on ? C2D_Color32(110, 230, 150, 255) : C2D_Color32(90, 94, 120, 255));
        PanelText(name, x + 10, y + 7, 0.55f, C2D_Color32(240, 242, 255, 255), 0);
        PanelText(state, x + (i != PB_TRAINER && i != PB_CLOSE ? 22 : 10), y + 28, 0.45f,
                  on ? C2D_Color32(140, 235, 170, 255) : C2D_Color32(160, 166, 196, 255), 0);
    }
    PanelText("ZL or tap the dark screen: this panel", 160, 218, 0.4f,
              C2D_Color32(120, 128, 170, 255), C2D_AlignCenter);
}

// Watches the game's picture pointers around the one found damaged: when one changes to
// something that isn't a picture, logs it (name, value, screen) and puts the picture back.
#define WATCH(name) { #name, &name, NULL }
extern Image *g_winGfx, *g_bg5, *g_bg4, *g_bg3, *g_bg2, *g_bg1, *g_gfxFlarePlanet,
    *g_beamSparkGfxP1, *g_beamSparkGfxP0, *g_gfxLogoBirdFlare, *g_gfxFlareScoop, *g_sparkGfx,
    *g_gfxFlareStreakGuard, *g_gfxFlareLaser, *g_gfxFlareStreakBig, *g_flashGfx,
    *g_gfxFlareAtmos, *g_gfxFlareBomb3, *g_gfxFlareBomb2, *g_gfxFlareBomb, *g_gfxFlareSpark,
    *g_gfxShieldNew;
static struct { const char *name; Image **var; Image *good; } s_watch[] = {
    WATCH(g_winGfx), WATCH(g_bg5), WATCH(g_bg4), WATCH(g_bg3), WATCH(g_bg2), WATCH(g_bg1),
    WATCH(g_gfxFlarePlanet), WATCH(g_beamSparkGfxP1), WATCH(g_beamSparkGfxP0),
    WATCH(g_gfxLogoBirdFlare), WATCH(g_gfxFlareScoop), WATCH(g_sparkGfx),
    WATCH(g_gfxFlareStreakGuard), WATCH(g_gfxFlareLaser), WATCH(g_gfxFlareStreakBig),
    WATCH(g_flashGfx), WATCH(g_gfxFlareAtmos), WATCH(g_gfxFlareBomb3), WATCH(g_gfxFlareBomb2),
    WATCH(g_gfxFlareBomb), WATCH(g_gfxFlareSpark), WATCH(g_gfxShieldNew),
};

static void WatchPictures(void)
{
    unsigned i;
    for (i = 0; i < sizeof(s_watch) / sizeof(s_watch[0]); i++) {
        Image *now = *s_watch[i].var;
        if (now == s_watch[i].good)
            continue;
        if (now == NULL || LiveHas(now)) {          // loaded, replaced or cleared by the game
            s_watch[i].good = now;
            continue;
        }
        PortLog("Damaged %s = %p (screen %d): put back\n", s_watch[i].name, (void *)now, g_state);
        PortTrace("damaged %s = %p (screen %d), put back", s_watch[i].name, (void *)now, g_state);
        *s_watch[i].var = s_watch[i].good;
    }
}

// Applies a tap on the panel; closes it after a while unused.
static void PanelFrame(void)
{
    int i;

    if (!s_panelOpen) {
        s_panelTapX = s_panelTapY = -1;
        return;
    }
    if (s_panelTapX >= 0) {
        s_panelLastUse = osGetTime();
        for (i = 0; i < PB_COUNT; i++) {
            float x, y;
            PanelButtonRect(i, &x, &y);
            if (s_panelTapX < x || s_panelTapX >= x + PB_W || s_panelTapY < y || s_panelTapY >= y + PB_H)
                continue;
            s_panelFlash = i;
            s_panelFlashUntil = osGetTime() + 150;
            switch (i) {
            case PB_DEBUG:      // shown at once: the panel closes to show it
                s_showLog = !s_showLog;
                s_logAutoHide = false;
                s_panelOpen = false;
                break;
            case PB_TRAINER:
                s_trainerOpen = true;
                s_panelOpen = false;
                break;
            case PB_PICTURE:
                s_stretch = !s_stretch;
                SaveDisplayCfg();
                break;
            case PB_FLIP:
                s_flipped = !s_flipped;
                SaveDisplayCfg();
                break;
            case PB_BOTTOM:
                s_mirrorMode = (s_mirrorMode + 1) % 3;
                SaveDisplayCfg();
                break;
            case PB_CLOSE:
                s_panelOpen = false;
                break;
            }
            if (!s_panelOpen)
                s_touchBlocked = true;      // the finger still down mustn't reach the game
        }
        s_panelTapX = s_panelTapY = -1;
        s_bottomDirty = true;
    }
    if (s_panelOpen && osGetTime() - s_panelLastUse > PANEL_IDLE_MS) {
        s_panelOpen = false;
        s_bottomDirty = true;
    }
}

// The canvas as a picture.
static C2D_Image CanvasImage(void)
{
    static Tex3DS_SubTexture sub;
    C2D_Image image = { &s_canvasTex, &sub };
    float top = 1.0f, bottom = 1.0f - (float)CANVAS_H / 512;

    sub.width = CANVAS_W;
    sub.height = CANVAS_H;
    sub.left = 0.0f;
    sub.right = (float)CANVAS_W / 1024;
    sub.top = s_flipped ? bottom : top;
    sub.bottom = s_flipped ? top : bottom;
    return image;
}

// Draws the canvas onto the top screen (400x240 units; 800x240 pixels in wide mode).
static void Present(void)
{
    C2D_Image image = CanvasImage();

    C2D_SceneBegin(s_top);
    C2D_TargetClear(s_top, 0xFF000000);
    C2D_ViewReset();
    SetBlend(5);
    if (s_stretch)
        C2D_DrawImageAt(image, 0, 0, 0.5f, NULL, 400.0f / CANVAS_W, 240.0f / CANVAS_H);
    else
        C2D_DrawImageAt(image, 40, 0, 0.5f, NULL, 320.0f / CANVAS_W, 240.0f / CANVAS_H);

    // Bottom screen: the same picture at 320x240 where touch is useful, so the touch screen
    // works as a visible mouse. When it shows nothing it isn't redrawn and its light is off.
    s_mirror = s_mirrorMode == 1 || (s_mirrorMode == 0 && AutoMirror());
    // The panel shows itself once, the first time the bottom screen is free after the menus.
    if (s_mirror)
        s_seenMenu = true;
    else if (s_seenMenu && !s_panelIntroDone && !s_trainerOpen && s_cardFrame != s_frame) {
        s_panelIntroDone = true;
        s_panelOpen = true;
        s_panelLastUse = osGetTime();
    }
    {
        bool toast = osGetTime() < s_toastUntil;
        bool card = s_cardFrame == s_frame;
        bool lit = s_mirror || s_showLog || toast || s_trainerOpen || s_panelOpen || card;
        if ((int)lit != s_backlight) {
            if (lit)
                BottomLight(true);
            else
                BottomLight(false);
            s_backlight = lit;
            s_bottomDirty = true;
        }
        if (!lit && !s_bottomDirty)
            return;
        s_bottomDirty = toast || s_panelOpen || card;   // keep redrawing while these show
        C2D_SceneBegin(s_bottom);
        C2D_ViewReset();
        SetBlend(5);
        if (s_mirror)
            C2D_DrawImageAt(image, 0, 0, 0.5f, NULL, 320.0f / CANVAS_W, 240.0f / CANVAS_H);
        else
            C2D_TargetClear(s_bottom, 0xFF000000);
        if (s_mirror && g_state == 9 && !s_trainerOpen) {   // shop: the save keys, readable
            char line[96];
            C2D_Text text;
            snprintf(line, sizeof(line), "B: leave shop   L+X: save, quit   R+X: save, menu  (%d left)", g_lives);
            C2D_TextBufClear(s_textBuf);
            C2D_TextParse(&text, s_textBuf, line);
            C2D_TextOptimize(&text);
            SetBlend(1);
            C2D_DrawRectSolid(0, 222, 0.5f, 320, 18, C2D_Color32(0, 0, 0, 210));
            C2D_DrawText(&text, C2D_WithColor | C2D_AlignCenter, 160, 225, 0.5f, 0.42f, 0.42f,
                         0xFFFFE080);
        }
        if (s_trainerOpen)
            DrawTrainer();
        if (toast) {
            static const char *const names[3] = {
                "Bottom screen: automatic", "Bottom screen: always on", "Bottom screen: off" };
            C2D_Text text;
            C2D_TextBufClear(s_textBuf);
            C2D_TextParse(&text, s_textBuf, names[s_mirrorMode]);
            C2D_TextOptimize(&text);
            SetBlend(1);
            C2D_DrawRectSolid(40, 100, 0.5f, 240, 40, C2D_Color32(0, 0, 0, 220));
            C2D_DrawText(&text, C2D_WithColor | C2D_AlignCenter, 160, 110, 0.5f, 0.6f, 0.6f,
                         0xFFFFFFFF);
        }
    }
    SetBlend(1);
    if (s_touching && s_mirror) {
        float x = s_mouseX * 320.0f / 800, y = s_mouseY * 240.0f / 600;
        C2D_DrawRectSolid(x - 6, y - 0.5f, 0.5f, 12, 1, 0xFF00FFFF);
        C2D_DrawRectSolid(x - 0.5f, y - 6, 0.5f, 1, 12, 0xFF00FFFF);
    }
    if (s_showLog && !s_panelOpen) {
        int i;
        C2D_Text text;

        C2D_TextBufClear(s_textBuf);
        C2D_DrawRectSolid(0, 0, 0.5f, 320, 240, C2D_Color32(0, 0, 0, 200));
        for (i = 0; i < LOG_LINES + 2; i++) {
            const char *line = i < LOG_LINES ? s_log[(s_logNext + i) % LOG_LINES] : s_speedLine[i - LOG_LINES];
            if (line[0] == 0)
                continue;
            C2D_TextParse(&text, s_textBuf, line);
            C2D_TextOptimize(&text);
            C2D_DrawText(&text, C2D_WithColor, 2, 1 + i * 9.6f, 0.5f, 0.38f, 0.38f,
                         i < LOG_LINES ? 0xFFFFFFFF : 0xFF60FFFF);
        }
    }
    if (s_panelOpen)
        DrawPanel();
    else if (s_cardFrame == s_frame) {
        char detail[64];
        if (s_cardTotal > 0)
            snprintf(detail, sizeof(detail), "%d of %d  -  first start only", s_cardDone, s_cardTotal);
        else
            snprintf(detail, sizeof(detail), "%d  -  first start only", s_cardDone);
        DrawBottomCard(s_cardTitle, detail, s_cardTotal > 0 ? (float)s_cardDone / s_cardTotal : -1);
    }
}

// Loading readout: when the game hasn't shown a frame for a while (it's loading), shows what
// it's loading on the bottom screen, without touching the game's picture.
void PortBusy(const char *what)
{
    u64 now = osGetTime();
    C2D_Text text;
    char line[160];
    const char *base;

    if (!s_frameOpen || s_quit || now - s_lastFlipMs < 700 || now - s_lastBusyMs < 250)
        return;
    s_lastBusyMs = now;
    base = strrchr(what, '/');
    base = base ? base + 1 : what;
    C2D_SceneBegin(s_bottom);
    C2D_ViewReset();
    (void)text;
    snprintf(line, sizeof(line), "%.40s", base);
    DrawBottomCard("Loading", line, -1);
    if (s_backlight != 1) {
        BottomLight(true);
        s_backlight = 1;
    }
    C3D_FrameEnd(0);
    BeginFrame();
    s_bottomDirty = true;
}

// Logs loads that take long (L+R shows the log).
static void LogSlow(const char *what, u64 start)
{
    u64 ms = osGetTime() - start;
    if (ms >= 300)
        PortLog("slow: %s %llu ms\n", what, (unsigned long long)ms);
}

// Speed readout on the last lines of the bottom screen, twice a second. Times are the worst
// frame of the period; a frame has 16.7 ms at full speed.
static void SpeedReadout(void)
{
    static u64 periodStart;
    static unsigned frames, maxDraws, maxSwitches;
    static float maxCpu, maxGpu;
    u64 now = svcGetSystemTick();
    float cpu = C3D_GetProcessingTime(), gpu = C3D_GetDrawingTime();

    if (cpu > maxCpu) maxCpu = cpu;
    if (gpu > maxGpu) maxGpu = gpu;
    if (s_draws > maxDraws) maxDraws = s_draws;
    if (s_blendSwitches > maxSwitches) maxSwitches = s_blendSwitches;
    s_draws = 0;
    s_blendSwitches = 0;
    frames++;
    if (periodStart == 0)
        periodStart = now;
    if (now - periodStart >= SYSCLOCK_ARM11 / 2) {
        float fps = frames * (float)SYSCLOCK_ARM11 / (now - periodStart);
        snprintf(s_speedLine[0], sizeof(s_speedLine[0]), "%2.0f fps   cpu %4.1f ms   gpu %4.1f ms",
                 fps, maxCpu, maxGpu);
        snprintf(s_speedLine[1], sizeof(s_speedLine[1]), "sprites %u   blend changes %u",
                 maxDraws, maxSwitches);
        periodStart = now;
        frames = maxDraws = maxSwitches = 0;
        maxCpu = maxGpu = 0;
    }
}

// The game's font has capital letters, digits, comma, full stop and space only.
static void FilterText(const char *in, char *out, int max)
{
    int n = 0;
    for (; *in && n < max; in++) {
        char c = *in;
        if (c >= 'a' && c <= 'z')
            c = (char)(c - 'a' + 'A');
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ',' || c == '.' || c == ' ')
            out[n++] = c;
    }
    out[n] = 0;
}

bool PortTextEntry(char *buf, int len, int masked, const void *field)
{
    bool fresh = field != s_textField || s_frame - s_textFrame > 2;
    bool changed = false;

    if (len > (int)sizeof(s_kbBuf) - 1)
        len = (int)sizeof(s_kbBuf) - 1;
    if (s_kbDone && field == s_textField) {
        s_kbDone = false;
        if (s_kbOk) {
            FilterText(s_kbBuf, buf, len);
            changed = true;
        }
    } else if (!s_kbPending && !s_kbDone && (fresh || s_xPressed)) {
        snprintf(s_kbBuf, sizeof(s_kbBuf), "%.*s", len, buf);
        s_kbMax = len;
        s_kbMasked = masked != 0;
        s_kbPending = true;
    }
    s_xPressed = false;
    s_textField = field;
    s_textFrame = s_frame;
    return changed;
}

// Called between frames: shows the system keyboard (the game waits meanwhile).
static void RunKeyboard(void)
{
    SwkbdState kb;
    char out[260];
    SwkbdButton button;

    s_kbPending = false;
    swkbdInit(&kb, SWKBD_TYPE_WESTERN, 2, s_kbMax);
    swkbdSetInitialText(&kb, s_kbBuf);
    swkbdSetHintText(&kb, s_kbMasked ? "Password" : "Letters, digits, space");
    if (s_kbMasked)
        swkbdSetPasswordMode(&kb, SWKBD_PASSWORD_HIDE_DELAY);
    swkbdSetValidation(&kb, SWKBD_ANYTHING, 0, 0);
    out[0] = 0;
    button = swkbdInputText(&kb, out, sizeof(out));
    s_kbOk = button == SWKBD_BUTTON_CONFIRM;
    if (s_kbOk)
        snprintf(s_kbBuf, sizeof(s_kbBuf), "%s", out);
    s_kbDone = true;
    s_waitRelease = true;
    if (s_wide)
        gfxSetWide(true);
    s_bottomDirty = true;
}

void SysFlip(void)
{
    if (s_quit) {                   // closing: no more drawing, just keep input current
        PollInput();
        return;
    }
    {
        u64 gap = osGetTime() - s_lastFlipMs;   // the game's own time since the last frame
        if (s_lastFlipMs && gap > 250 && gap <= 3000)
            ReportPause(gap);
    }
    if (!s_frameOpen)
        BeginFrame();
    Present();
    SpeedReadout();
    C3D_FrameEnd(0);
    s_frameOpen = false;
    if (s_kbPending)
        RunKeyboard();
    s_touchAge = s_touching ? s_touchAge + 1 : 0;
    TrainerFrame();
    PanelFrame();
    WatchPictures();
    s_frame++;
    ReleaseFreed(false);
    AudioTick();
    HandleSystem();
    // Once the system asks the game to close (HOME > Close, power button), the graphics chip
    // is no longer ours: starting another frame would wait forever.
    if (!s_quit)
        BeginFrame();
    if (osGetTime() - s_lastFlipMs > 3000) {   // after a long load
        if (s_lastFlipMs && g_state != 5)
            ReportPause(osGetTime() - s_lastFlipMs);
        ReportLoad();
    }
    s_lastFlipMs = osGetTime();
    memcpy(s_statsAtFlip, g_loadStats, sizeof(s_statsAtFlip));
    memcpy(s_profAtFlip, s_prof, sizeof(s_profAtFlip));
}

void SysSetMaxFps(int fps) { (void)fps; }      // the screen's 60 Hz sets the pace
void SysSetVSync(bool on) { (void)on; }
void SysSetInterpolation(int mode) { (void)mode; }
bool SysInterpolating(void) { return false; }

static u8 ToByte(float v)
{
    return (u8)(v <= 0 ? 0 : v >= 1 ? 255 : v * 255.0f + 0.5f);
}

void SysSetClearColor(float r, float g, float b, float a)
{
    (void)a;
    s_clearColor = C2D_Color32(ToByte(r), ToByte(g), ToByte(b), 255);
}

void SysSetWorldView(float x, float y, float rotation, float zoom, bool clear)
{
    (void)x; (void)y; (void)rotation; (void)zoom;
    if (clear && s_frameOpen)
        C2D_TargetClear(s_canvasTarget, s_clearColor);
}

void SysMinimize(void) {}
bool SysHasFocus(void) { return true; }
void SysSetIcon(const char *icoFile) { (void)icoFile; }
void SysDisableScreenSaver(void) {}
void SysSetFullscreen(const bool fullscreen) { (void)fullscreen; }
void SysSetFocusCallback(void (*fn)(bool focused)) { (void)fn; }
bool SysScreenshot(const char *file, int w, int h) { (void)file; (void)w; (void)h; return false; }
int  SysDesktopWidth(void) { return 800; }      // never "windowed"
int  SysDesktopHeight(void) { return 600; }

void SysMessageBox(const char *title, const char *text)
{
    PortLog("%s: %s\n", title, text);
}

// ---------------------------------------------------------------------------------------------
// Time
// ---------------------------------------------------------------------------------------------

unsigned SysMillis(void)
{
    return (unsigned)(svcGetSystemTick() / CPU_TICKS_PER_MSEC) + 86400000u;
}

long long SysPerfCounter(void) { return (long long)svcGetSystemTick(); }
long long SysPerfFreq(void)    { return (long long)SYSCLOCK_ARM11; }

#define FILETIME_1970 116444736000000000LL

long long SysFileTimeNow(void)
{
    // osGetTime: milliseconds since 1900-01-01; 1900 to 1970 is 2208988800 s.
    long long ms1970 = (long long)osGetTime() - 2208988800000LL;
    return ms1970 * 10000 + FILETIME_1970;
}

void SysFileTimeToDate(long long ft, SysDate *out)
{
    long long secs, days, z, era, doe, yoe, doy, mp, y;
    long long rem;

    memset(out, 0, sizeof(*out));
    if (ft < 0)
        return;
    secs = ft / 10000000;
    days = secs / 86400;
    rem = secs % 86400;
    out->dayOfWeek = (unsigned short)((days + 1) % 7);
    out->hour = (unsigned short)(rem / 3600);
    out->minute = (unsigned short)(rem / 60 % 60);
    out->second = (unsigned short)(rem % 60);
    out->milliseconds = (unsigned short)(ft / 10000 % 1000);
    z = days + 584694;
    era = z / 146097;
    doe = z - era * 146097;
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = yoe + era * 400;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    out->day = (unsigned short)(doy - (153 * mp + 2) / 5 + 1);
    out->month = (unsigned short)(mp < 10 ? mp + 3 : mp - 9);
    out->year = (unsigned short)(out->month <= 2 ? y + 1 : y);
}

// The console keeps local time only, so UTC and local are the same here.
void SysUtcDate(SysDate *out)   { SysFileTimeToDate(SysFileTimeNow(), out); }
void SysLocalDate(SysDate *out) { SysFileTimeToDate(SysFileTimeNow(), out); }

// ---------------------------------------------------------------------------------------------
// Files, folders, programs
// ---------------------------------------------------------------------------------------------

const char *SysUserFolder(void) { return GAME_DIR; }

const char *SysAppPath(const char *rel)
{
    static char path[1024];
    snprintf(path, sizeof(path), GAME_DIR "/%s", rel);
    return path;
}

bool SysFileExists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

bool SysMakeDir(const char *path)
{
    return mkdir(path, 0777) == 0;
}

// Game data files: on the SD card (sdmc:/3ds/warblade/data/, wins) or inside the .cia
// (romfs:/data/). Both folders are listed once at start; after that, finding a file, or
// finding that it doesn't exist (the game asks for every sound as .wav first, and probes
// 600 level names), needs no card access. A lookup on the card reads the folder from the
// start, slowly. Names match ignoring case, as on the PC (the .cia's files are case-sensitive).
typedef struct {
    char *rel;                  // under data/, lowercase
    char *real;                 // full path, real case
} DataFile;

#define DATA_HASH 8192          // power of two
static DataFile *s_dataFiles;
static int       s_dataCount, s_dataCap;
static int      *s_dataHash;    // index + 1, 0 = empty

static unsigned HashLower(const char *s)
{
    unsigned h = 2166136261u;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c >= 'A' && c <= 'Z')
            c = (unsigned char)(c - 'A' + 'a');
        else if (c == '\\')
            c = '/';
        h = (h ^ c) * 16777619u;
    }
    return h;
}

static bool SameLower(const char *lower, const char *s)
{
    for (; *lower && *s; lower++, s++) {
        char c = *s;
        if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
        else if (c == '\\')
            c = '/';
        if (*lower != c)
            return false;
    }
    return *lower == *s;
}

// Index in s_dataFiles of `rel` (a path under data/, any case), or -1.
static int DataFind(const char *rel)
{
    unsigned slot;

    if (!s_dataHash)
        return -1;
    slot = HashLower(rel) & (DATA_HASH - 1);
    while (s_dataHash[slot]) {
        int i = s_dataHash[slot] - 1;
        if (SameLower(s_dataFiles[i].rel, rel))
            return i;
        slot = (slot + 1) & (DATA_HASH - 1);
    }
    return -1;
}

static void DataAdd(const char *rel, const char *real)
{
    unsigned slot;
    char *lower;
    size_t k;

    if (!s_dataHash || s_dataCount >= DATA_HASH / 2 || DataFind(rel) >= 0)
        return;             // (already there: the SD card's copy was added first)
    if (s_dataCount == s_dataCap) {
        DataFile *grown = realloc(s_dataFiles, (s_dataCap = s_dataCap ? s_dataCap * 2 : 512) * sizeof(DataFile));
        if (!grown)
            return;
        s_dataFiles = grown;
    }
    lower = strdup(rel);
    if (!lower)
        return;
    for (k = 0; lower[k]; k++)
        if (lower[k] >= 'A' && lower[k] <= 'Z')
            lower[k] = (char)(lower[k] - 'A' + 'a');
    s_dataFiles[s_dataCount].rel = lower;
    s_dataFiles[s_dataCount].real = strdup(real);
    if (!s_dataFiles[s_dataCount].real) {
        free(lower);
        return;
    }
    slot = HashLower(lower) & (DATA_HASH - 1);
    while (s_dataHash[slot])
        slot = (slot + 1) & (DATA_HASH - 1);
    s_dataHash[slot] = ++s_dataCount;
}

// Lists a folder on the SD card with the system's calls (they say which entries are folders).
static void ListSdData(FS_Archive arch, const char *sub, int depth)
{
    char path[512], rel[512], name[512];
    FS_DirectoryEntry entries[16];
    Handle dir;
    u32 n, i;

    snprintf(path, sizeof(path), GAME_DIR_FS "/data%s%s", *sub ? "/" : "", sub);
    if (depth > 8 || R_FAILED(FSUSER_OpenDirectory(&dir, arch, fsMakePath(PATH_ASCII, path))))
        return;
    while (R_SUCCEEDED(FSDIR_Read(dir, &n, 16, entries)) && n > 0) {
        for (i = 0; i < n; i++) {
            ssize_t len = utf16_to_utf8((uint8_t *)name, entries[i].name, sizeof(name) - 1);
            if (len <= 0)
                continue;
            name[len < (ssize_t)sizeof(name) ? len : (ssize_t)sizeof(name) - 1] = 0;
            snprintf(rel, sizeof(rel), "%s%s%s", sub, *sub ? "/" : "", name);
            if (entries[i].attributes & FS_ATTRIBUTE_DIRECTORY) {
                ListSdData(arch, rel, depth + 1);
            } else {
                char real[600];
                snprintf(real, sizeof(real), GAME_DIR "/data/%s", rel);
                DataAdd(rel, real);
            }
        }
    }
    FSDIR_Close(dir);
}

// Lists a folder inside the .cia (all in memory: quick).
static void ListRomfsData(const char *sub, int depth)
{
    char path[512], child[600], rel[512];
    DIR *d;
    struct dirent *ent;

    snprintf(path, sizeof(path), "romfs:/data%s%s", *sub ? "/" : "", sub);
    if (depth > 8 || (d = opendir(path)) == NULL)
        return;
    while ((ent = readdir(d)) != NULL) {
        DIR *sd;
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        snprintf(rel, sizeof(rel), "%s%s%s", sub, *sub ? "/" : "", ent->d_name);
        snprintf(child, sizeof(child), "romfs:/data/%s", rel);
        if ((sd = opendir(child)) != NULL) {
            closedir(sd);
            ListRomfsData(rel, depth + 1);
        } else {
            DataAdd(rel, child);
        }
    }
    closedir(d);
}

static void BuildDataIndex(void)
{
    FS_Archive arch;
    u64 t0 = osGetTime();
    int sd;

    s_dataHash = calloc(DATA_HASH, sizeof(int));
    if (!s_dataHash)
        return;
    if (R_SUCCEEDED(FSUSER_OpenArchive(&arch, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, "")))) {
        ListSdData(arch, "", 0);
        FSUSER_CloseArchive(arch);
    }
    sd = s_dataCount;
    ListRomfsData("", 0);
    PortLog("Data: %d files on the SD card, %d in the .cia (%llu ms)\n", sd, s_dataCount - sd,
            (unsigned long long)(osGetTime() - t0));
}

// The data files found at start, for converting all sounds once (n3ds_audio.c).
int PortDataCount(void) { return s_dataCount; }
const char *PortDataReal(int i) { return i >= 0 && i < s_dataCount ? s_dataFiles[i].real : ""; }

// Game data: a file under sdmc:/3ds/warblade/data/ on the SD card wins; otherwise the copy
// built into the .cia. For a file that is in neither, a name that fails at once.
const char *PortDataPath(const char *path)
{
    static char bufs[4][512];
    static int next;
    static const char prefix[] = GAME_DIR "/data/";
    const char *rel;
    char *b;
    int i;

    if (strncasecmp(path, prefix, sizeof(prefix) - 1) != 0)
        return path;
    rel = path + sizeof(prefix) - 1;
    i = DataFind(rel);
    if (i >= 0)
        return s_dataFiles[i].real;
    b = bufs[next++ & 3];
    snprintf(b, sizeof(bufs[0]), "romfs:/data/%s", rel);
    return b;
}

void SysOpenUrl(const char *url) { (void)url; }
void SysOpenJukebox(void) {}

// The data archive (a tar), indexed once.
typedef struct PacEntry {
    char name[104];
    long offset;
    long size;
} PacEntry;

static int       s_pacFd = -1;
static PacEntry *s_pacEntries;
static int       s_pacCount;
static long      s_pacSize;      // of the archive file, to notice a changed one
static int      *s_pacHash;      // index + 1, 0 = empty
static unsigned  s_pacHashSize;  // power of two

static long OctalField(const unsigned char *p, int n)
{
    long v = 0;
    int i;
    for (i = 0; i < n && p[i] >= '0' && p[i] <= '7'; i++)
        v = v * 8 + (p[i] - '0');
    return v;
}

// Reads `size` bytes at `offset` of an open file, in as few system calls as possible.
static bool ReadAt(int fd, long offset, void *buf, size_t size)
{
    size_t done = 0;

    if (lseek(fd, offset, SEEK_SET) != offset)
        return false;
    while (done < size) {
        ssize_t n = read(fd, (char *)buf + done, size - done);
        if (n <= 0)
            return false;
        done += (size_t)n;
    }
    return true;
}

static void PacHashBuild(void)
{
    int i;

    free(s_pacHash);
    for (s_pacHashSize = 1024; s_pacHashSize < (unsigned)s_pacCount * 2; s_pacHashSize *= 2)
        ;
    s_pacHash = calloc(s_pacHashSize, sizeof(int));
    if (!s_pacHash)
        return;
    for (i = 0; i < s_pacCount; i++) {
        unsigned slot = HashLower(s_pacEntries[i].name) & (s_pacHashSize - 1);
        while (s_pacHash[slot])
            slot = (slot + 1) & (s_pacHashSize - 1);
        s_pacHash[slot] = i + 1;
    }
}

#define PAC_INDEX_KEY "#archive-index"

void PacAddArchive(const char *path)
{
    unsigned char hdr[512];
    long pos = 0;
    int cap = 0;
    const char *found = NULL;
    const FcEntry *cached;
    u64 t0 = osGetTime();

    // The SD card's data folder or the copy inside the .cia (PortDataPath), then next to the .3dsx.
    found = PortDataPath(path);
    s_pacFd = open(found, O_RDONLY);
    if (s_pacFd < 0) {
        found = GAME_DIR "/warblade.pac";
        s_pacFd = open(found, O_RDONLY);
    }
    if (s_pacFd < 0) {
        PortLog("ERROR: warblade.pac not found.\nPut it in %s/data/\n", GAME_DIR);
        return;
    }
    s_pacSize = (long)lseek(s_pacFd, 0, SEEK_END);
    PortLog("Archive: %s\n", found);
    // Its index from the last start, if the archive is the same.
    cached = FcFind(PAC_INDEX_KEY);
    if (cached && cached->info[0] == (u32)s_pacSize && cached->info[1] == sizeof(PacEntry) &&
        cached->size && cached->size % sizeof(PacEntry) == 0 &&
        (s_pacEntries = malloc(cached->size)) != NULL) {
        if (FcRead(cached, s_pacEntries)) {
            s_pacCount = (int)(cached->size / sizeof(PacEntry));
        } else {
            free(s_pacEntries);
            s_pacEntries = NULL;
        }
    }
    if (s_pacCount == 0) {
        while (ReadAt(s_pacFd, pos, hdr, 512) && hdr[0] != 0) {
            long size = OctalField(hdr + 124, 12);
            char type = (char)hdr[156];

            if (type == '0' || type == 0) {
                PacEntry *e;
                if (s_pacCount == cap) {
                    cap = cap ? cap * 2 : 1024;
                    s_pacEntries = realloc(s_pacEntries, cap * sizeof(PacEntry));
                }
                e = &s_pacEntries[s_pacCount++];
                snprintf(e->name, sizeof(e->name), "%.100s", (const char *)hdr);
                e->offset = pos + 512;
                e->size = size;
            }
            pos += 512 + (size + 511) / 512 * 512;
        }
        if (s_pacCount) {
            u32 info[5] = { (u32)s_pacSize, sizeof(PacEntry), 0, 0, 0 };
            FcAdd(PAC_INDEX_KEY, info, s_pacEntries, s_pacCount * sizeof(PacEntry));
        }
    }
    PacHashBuild();
    PortLog("Archive: %d files (%llu ms)\n", s_pacCount, (unsigned long long)(osGetTime() - t0));
    PrecacheAll();
}

static const PacEntry *PacFind(const char *name)
{
    unsigned slot;

    if (!s_pacHash)
        return NULL;
    slot = HashLower(name) & (s_pacHashSize - 1);
    while (s_pacHash[slot]) {
        const PacEntry *e = &s_pacEntries[s_pacHash[slot] - 1];
        if (strcasecmp(e->name, name) == 0)
            return e;
        slot = (slot + 1) & (s_pacHashSize - 1);
    }
    return NULL;
}

static void *PacLoadUntimed(const char *name, size_t *size);

// Reads a whole file, from the archive or else from the data folders; free() the result.
static void *PacLoad(const char *name, size_t *size)
{
    u64 t = osGetTime();
    void *data = PacLoadUntimed(name, size);
    PortProf(PROF_ARCHIVE, osGetTime() - t);
    return data;
}

static void *PacLoadUntimed(const char *name, size_t *size)
{
    const PacEntry *e = PacFind(name);
    char *data;

    PortBusy(name);
    if (e == NULL) {
        int i = DataFind(name);
        int fd;
        long n;

        if (i < 0 || (fd = open(s_dataFiles[i].real, O_RDONLY)) < 0)
            return NULL;
        n = (long)lseek(fd, 0, SEEK_END);
        data = n >= 0 ? malloc(n + 1) : NULL;
        if (data && !ReadAt(fd, 0, data, n)) {
            free(data);
            data = NULL;
        }
        close(fd);
        if (data) {
            data[n] = 0;
            *size = n;
        }
        return data;
    }
    data = malloc(e->size + 1);
    if (data == NULL)
        return NULL;
    if (s_pacFd < 0 || !ReadAt(s_pacFd, e->offset, data, e->size)) {
        free(data);
        return NULL;
    }
    data[e->size] = 0;
    *size = e->size;
    return data;
}

bool PacExists(const char *name)
{
    return PacFind(name) != NULL || DataFind(name) >= 0;
}

bool PacRead(const char *name, void *buf, unsigned size)
{
    size_t n = 0;
    void *data = PacLoad(name, &n);
    if (data == NULL)
        return false;
    memcpy(buf, data, n < size ? n : size);
    free(data);
    return true;
}

// ---------------------------------------------------------------------------------------------
// Images
// ---------------------------------------------------------------------------------------------

struct Image {
    C3D_Tex tex;
    bool hasTex;
    float w, h;                 // original size, as the game sees it
    float kx, ky;               // original pixels -> texture coordinates
    bool freed;
    unsigned freedFrame;
    Image *nextFreed;
    bool tinted;
    float r, g, b, a;
    short mode;
    char name[64];              // the file, for the keep list
};

// Freed pictures are kept in memory (up to KEEP_BYTES, newest first) so that loading the
// same picture again (shop items, enemies between levels) doesn't touch the SD card.
#define KEEP_BYTES (12 * 1024 * 1024)

typedef struct DeadTex {
    C3D_Tex tex;
    unsigned frame;
    char name[64];
    float w, h, kx, ky;
    struct DeadTex *next;
} DeadTex;

static Image   *s_freedImages;

// Every picture the game holds, so that a damaged pointer is recognised instead of read
// (a crash on the level "Deja vu": a sprite queue held the value 100 as a picture).
#define LIVE_SLOTS 8192                 // power of two
#define LIVE_GONE  ((Image *)1)         // removed
static Image *s_live[LIVE_SLOTS];

static unsigned LiveSlot(const Image *img)
{
    return (unsigned)(((uintptr_t)img >> 3) * 2654435761u) & (LIVE_SLOTS - 1);
}

static void LiveAdd(Image *img)
{
    unsigned i = LiveSlot(img), n;
    for (n = 0; n < LIVE_SLOTS; n++, i = (i + 1) & (LIVE_SLOTS - 1))
        if (s_live[i] == NULL || s_live[i] == LIVE_GONE) {
            s_live[i] = img;
            return;
        }
}

static void LiveRemove(const Image *img)
{
    unsigned i = LiveSlot(img), n;
    for (n = 0; n < LIVE_SLOTS && s_live[i]; n++, i = (i + 1) & (LIVE_SLOTS - 1))
        if (s_live[i] == img) {
            s_live[i] = LIVE_GONE;
            return;
        }
}

static bool LiveHas(const Image *img)
{
    unsigned i, n;
    if (img == NULL || ((uintptr_t)img & 3) != 0)
        return false;
    i = LiveSlot(img);
    for (n = 0; n < LIVE_SLOTS && s_live[i]; n++, i = (i + 1) & (LIVE_SLOTS - 1))
        if (s_live[i] == img)
            return true;
    return false;
}
static DeadTex *s_deadTex;

static void ReleaseFreed(bool all)
{
    Image **p = &s_freedImages;
    DeadTex **d = &s_deadTex;

    while (*p) {
        Image *img = *p;
        if (all || s_frame - img->freedFrame > 2) {
            *p = img->nextFreed;
            LiveRemove(img);
            free(img);
        } else {
            p = &img->nextFreed;
        }
    }
    // Keep the newest freed pictures up to KEEP_BYTES; delete the rest once the GPU is done.
    {
        size_t kept = 0;
        while (*d) {
            DeadTex *t = *d;
            bool gpuDone = s_frame - t->frame > 2;
            if (all || (gpuDone && kept + t->tex.size > KEEP_BYTES)) {
                *d = t->next;
                C3D_TexDelete(&t->tex);
                free(t);
            } else {
                kept += t->tex.size;
                d = &t->next;
            }
        }
    }
}

// Takes a kept picture back, if `file` was freed recently.
static bool TakeKept(Image *img, const char *file)
{
    DeadTex **d = &s_deadTex;
    while (*d) {
        DeadTex *t = *d;
        if (t->name[0] && strcmp(t->name, file) == 0) {
            *d = t->next;
            img->tex = t->tex;
            img->w = t->w;
            img->h = t->h;
            img->kx = t->kx;
            img->ky = t->ky;
            free(t);
            return true;
        }
        d = &t->next;
    }
    return false;
}

static int NextPow2(int n)
{
    int p = 8;
    while (p < n)
        p *= 2;
    return p;
}

// Pictures in the cache file, under their (lowercase) file name. info: original size,
// stored size, texture size (each as w | h << 16), texture format.
static bool CacheLoad(Image *img, const char *file)
{
    const FcEntry *e;
    u64 t0 = osGetTime(), t1;
    bool ok = false;

    e = FcFind(file);
    t1 = osGetTime();
    g_loadStats[0].openMs += t1 - t0;
    if (e == NULL)
        return false;
    {
        u32 ow = e->info[0] & 0xFFFF, oh = e->info[0] >> 16;
        u32 sw = e->info[1] & 0xFFFF, sh = e->info[1] >> 16;
        u32 tw = e->info[2] & 0xFFFF, th = e->info[2] >> 16;

        if (ow && oh && tw && th && C3D_TexInit(&img->tex, tw, th, (GPU_TEXCOLOR)e->info[3])) {
            if (img->tex.size == e->size && FcRead(e, img->tex.data)) {
                C3D_TexFlush(&img->tex);
                img->w = (float)ow;
                img->h = (float)oh;
                img->kx = (float)sw / ow / tw;
                img->ky = (float)sh / oh / th;
                ok = true;
            } else {
                C3D_TexDelete(&img->tex);
            }
        }
    }
    g_loadStats[0].readMs += osGetTime() - t1;
    if (ok) {
        g_loadStats[0].count++;
        g_loadStats[0].bytes += e->size;
    }
    return ok;
}

static void CacheSave(const Image *img, const char *file, int sw, int sh)
{
    u32 info[5];

    info[0] = (u32)img->w | (u32)img->h << 16;
    info[1] = (u32)sw | (u32)sh << 16;
    info[2] = (u32)img->tex.width | (u32)img->tex.height << 16;
    info[3] = (u32)img->tex.fmt;
    info[4] = 0;
    FcAdd(file, info, img->tex.data, img->tex.size);
}

// Decodes, shrinks and uploads a picture.
static bool Convert(Image *img, const char *file)
{
    size_t size = 0;
    unsigned char *data = PacLoad(file, &size);
    Picture full = {0}, small = {0};
    int sw, sh, tw, th;
    bool opaque, ok = false;

    if (data == NULL)
        return false;
    if (!picture_decode(data, size, &full)) {
        free(data);
        PortLog("Could not decode %s\n", file);
        return false;
    }
    free(data);
    // Fonts and small pictures keep every pixel; large ones are shrunk to save memory.
    if ((full.w * full.h <= KEEP_FULL_PX || strncasecmp(file, "abcd", 4) == 0 ||
         strncasecmp(file, "endfont", 7) == 0) && full.w <= 1024 && full.h <= 1024) {
        sw = full.w;
        sh = full.h;
    } else {
        sw = (int)(full.w * TEX_SCALE + 0.5f);
        sh = (int)(full.h * TEX_SCALE + 0.5f);
        if (sw < 1) sw = 1;
        if (sh < 1) sh = 1;
    }
    tw = NextPow2(sw);
    th = NextPow2(sh);
    if (tw > 1024 || th > 1024)
        goto done;
    if (sw == full.w && sh == full.h) {
        small = full;               // used as is
        full.rgba = NULL;
    } else if (!picture_scale(&full, sw, sh, &small)) {
        goto done;
    }
    opaque = picture_opaque(&small);
    if (!C3D_TexInit(&img->tex, tw, th, opaque ? GPU_RGB565 : GPU_RGBA8)) {
        PortLog("Out of graphics memory (%s)\n", file);
        goto done;
    }
    memset(img->tex.data, 0, img->tex.size);
    if (opaque)
        picture_tile565(&small, (uint16_t *)img->tex.data, tw);
    else
        picture_tile(&small, (uint32_t *)img->tex.data, tw, th);
    C3D_TexFlush(&img->tex);
    img->w = (float)full.w;
    img->h = (float)full.h;
    img->kx = (float)sw / full.w / tw;
    img->ky = (float)sh / full.h / th;
    CacheSave(img, file, sw, sh);
    ok = true;
done:
    picture_free(&full);
    picture_free(&small);
    return ok;
}

Image *ImgLoad(const char *file, bool hiDef, bool hasAlpha)
{
    Image *img;

    (void)hiDef;
    (void)hasAlpha;
    img = calloc(1, sizeof(Image));
    if (img == NULL)
        return NULL;
    {
        u64 start = osGetTime();
        PortBusy(file);
        if (!TakeKept(img, file) && !CacheLoad(img, file) && !Convert(img, file)) {
            free(img);
            PortProf(PROF_PICTURES, osGetTime() - start);
            return NULL;
        }
        LogSlow(file, start);
        PortProf(PROF_PICTURES, osGetTime() - start);
    }
    snprintf(img->name, sizeof(img->name), "%s", file);
    C3D_TexSetFilter(&img->tex, GPU_LINEAR, GPU_LINEAR);
    C3D_TexSetWrap(&img->tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    img->hasTex = true;
    img->r = img->g = img->b = img->a = 1.0f;
    img->mode = 1;
    LiveAdd(img);
    return img;
}

// Draws a progress screen (game coordinates) and shows it.
static void ProgressScreen(const char *title, int done, int total)
{
    C2D_Text text;
    char line[96];
    float frac = total > 0 ? (float)done / total : -1;

    if (!s_frameOpen)
        return;
    SetView();
    SetBlend(5);
    C2D_DrawRectangle(0, 0, 0.5f, 800, 600, C2D_Color32(20, 24, 54, 255), C2D_Color32(20, 24, 54, 255),
                      C2D_Color32(5, 6, 16, 255), C2D_Color32(5, 6, 16, 255));
    SetBlend(1);
    C2D_DrawRectangle(0, 150, 0.5f, 800, 4, C2D_Color32(255, 70, 40, 255), C2D_Color32(255, 170, 40, 255),
                      C2D_Color32(255, 70, 40, 255), C2D_Color32(255, 170, 40, 255));
    C2D_TextBufClear(s_textBuf);
    C2D_TextParse(&text, s_textBuf, "WARBLADE");
    C2D_TextOptimize(&text);
    C2D_DrawText(&text, C2D_WithColor | C2D_AlignCenter, 400, 70, 0.5f, 2.2f, 2.2f, C2D_Color32(255, 160, 70, 255));
    C2D_TextParse(&text, s_textBuf, title);
    C2D_TextOptimize(&text);
    C2D_DrawText(&text, C2D_WithColor | C2D_AlignCenter, 400, 250, 0.5f, 1.3f, 1.3f, 0xFFFFFFFF);
    RoundRect(140, 330, 520, 30, 6, C2D_Color32(84, 98, 168, 255));
    RoundRect(142, 332, 516, 26, 5, C2D_Color32(14, 18, 40, 255));
    if (frac >= 0) {
        float fill = 508 * (frac > 1 ? 1 : frac);
        if (fill >= 8)
            C2D_DrawRectangle(146, 336, 0.5f, fill, 18, C2D_Color32(255, 90, 40, 255), C2D_Color32(255, 170, 40, 255),
                              C2D_Color32(255, 90, 40, 255), C2D_Color32(255, 170, 40, 255));
        snprintf(line, sizeof(line), "%d%%", (int)(frac * 100 + 0.5f));
    } else {
        float t = (osGetTime() % 1200) / 1200.0f;
        C2D_DrawRectSolid(146 + t * 388, 336, 0.5f, 120, 18, C2D_Color32(255, 140, 40, 255));
        snprintf(line, sizeof(line), "%d", done);
    }
    C2D_TextParse(&text, s_textBuf, line);
    C2D_TextOptimize(&text);
    C2D_DrawText(&text, C2D_WithColor | C2D_AlignCenter, 400, 380, 0.5f, 1.0f, 1.0f, C2D_Color32(210, 215, 235, 255));
    C2D_TextParse(&text, s_textBuf, "First start only. Later starts are quick.");
    C2D_TextOptimize(&text);
    C2D_DrawText(&text, C2D_WithColor | C2D_AlignCenter, 400, 500, 0.5f, 0.8f, 0.8f, C2D_Color32(120, 128, 170, 255));
    snprintf(s_cardTitle, sizeof(s_cardTitle), "%s", title);
    s_cardDone = done;
    s_cardTotal = total;
    s_cardFrame = s_frame;
    SysFlip();
}

// For the sound loader: shows progress while sounds are converted the first time.
void PortProgress(const char *title, int done, int total)
{
    ProgressScreen(title, done, total);
}

static bool IsPicture(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot && (strcasecmp(dot, ".tga") == 0 || strcasecmp(dot, ".jpg") == 0 ||
                   strcasecmp(dot, ".jpeg") == 0 || strcasecmp(dot, ".png") == 0);
}

// Converts every picture not yet in the cache, so nothing converts mid-game.
static void PrecacheAll(void)
{
    int i, todo = 0, done = 0;
    u64 t0 = osGetTime();
    bool *need = calloc(s_pacCount ? s_pacCount : 1, sizeof(bool));

    if (!need)
        return;
    for (i = 0; i < s_pacCount; i++) {
        size_t k;
        char lower[128];

        if (!IsPicture(s_pacEntries[i].name))
            continue;
        // Cached under the lowercase name, as LoadGraphic asks for it.
        snprintf(lower, sizeof(lower), "%s", s_pacEntries[i].name);
        for (k = 0; lower[k]; k++)
            if (lower[k] >= 'A' && lower[k] <= 'Z')
                lower[k] = (char)(lower[k] - 'A' + 'a');
        if (!FcFind(lower)) {
            need[i] = true;
            todo++;
        }
    }
    if (todo)
        PortLog("Converting %d pictures...\n", todo);
    for (i = 0; i < s_pacCount && !s_quit; i++) {
        Image img;
        char lower[128];
        size_t k;

        if (!need[i])
            continue;
        snprintf(lower, sizeof(lower), "%s", s_pacEntries[i].name);
        for (k = 0; lower[k]; k++)
            if (lower[k] >= 'A' && lower[k] <= 'Z')
                lower[k] = (char)(lower[k] - 'A' + 'a');
        memset(&img, 0, sizeof(img));
        if (Convert(&img, lower))
            C3D_TexDelete(&img.tex);
        done++;
        if (done % 4 == 0 || done == todo)
            ProgressScreen("Preparing pictures", done, todo);
    }
    free(need);
    if (todo)
        FcFlush();
    PortLog("Pictures: checked in %llu ms\n", (unsigned long long)(osGetTime() - t0));
    if (!s_quit)
        AudioPrecacheAll();     // and every sound, so none is converted in the middle of play
}

void ImgFreePicture(Image *img)
{
    if (img->hasTex) {
        DeadTex *t = malloc(sizeof(DeadTex));
        if (t) {
            t->tex = img->tex;
            t->frame = s_frame;
            snprintf(t->name, sizeof(t->name), "%s", img->name);
            t->w = img->w;
            t->h = img->h;
            t->kx = img->kx;
            t->ky = img->ky;
            t->next = s_deadTex;
            s_deadTex = t;
        }
        img->hasTex = false;
    }
}

void ImgFree(Image *img)
{
    if (img == NULL || !LiveHas(img) || img->freed)
        return;
    ImgFreePicture(img);
    img->freed = true;
    img->freedFrame = s_frame;
    img->nextFreed = s_freedImages;
    s_freedImages = img;
}

// The game's sprite queues call this when something is queued (game/src/gfx/render.c).
void PortCheckQueued(const void *graphic, const void *caller)
{
    static const void *reported;
    if (graphic == NULL || LiveHas(graphic) || graphic == reported)
        return;
    reported = graphic;
    PortLog("Bad picture %p queued by code at %p (screen %d)\n", graphic, caller, g_state);
    PortTrace("bad picture %p queued by code at %p (screen %d)", graphic, caller, g_state);
}

// The sprite queues ask this before drawing; a pointer that isn't a picture counts as freed
// (skipped), and is reported once.
bool ImgIsFreed(const Image *img)
{
    if (!LiveHas(img)) {
        static const Image *reported;
        if (img != reported) {
            reported = img;
            PortLog("Bad picture %p skipped (screen %d)\n", (const void *)img, g_state);
            PortTrace("bad picture %p skipped (screen %d)", (const void *)img, g_state);
        }
        return true;
    }
    return img->freed;
}
float ImgWidth(Image *img)         { return LiveHas(img) ? img->w : 0; }
float ImgHeight(Image *img)        { return LiveHas(img) ? img->h : 0; }
void  ImgSetTextureQuality(Image *img, bool quality) { (void)img; (void)quality; }

void ImgSetAlphaMode(Image *img, short mode)
{
    if (LiveHas(img) && mode >= 0 && mode <= 6)
        img->mode = mode;
}

void ImgSetBlitColor(Image *img, float r, float g, float b, float a)
{
    if (!LiveHas(img))
        return;
    img->r = r < 1.0f ? r : 1.0f;
    img->g = g < 1.0f ? g : 1.0f;
    img->b = b < 1.0f ? b : 1.0f;
    img->a = a < 1.0f ? a : 1.0f;
    img->tinted = !(r == 1.0f && g == 1.0f && b == 1.0f && a == 1.0f);
}

// KGraphicGL's alpha modes. The back buffer's alpha stays 1, so DST_ALPHA is ONE.
static void SetBlend(int mode)
{
    GPU_BLENDFACTOR src = GPU_SRC_ALPHA, dst = GPU_ONE_MINUS_SRC_ALPHA;

    if (mode == s_blend)
        return;
    s_blendSwitches++;
    C2D_Flush();
    s_blend = mode;
    switch (mode) {
    case 0: src = GPU_SRC_ALPHA;           dst = GPU_ONE; break;
    case 1: src = GPU_SRC_ALPHA;           dst = GPU_ONE_MINUS_SRC_ALPHA; break;
    case 2: src = GPU_ONE;                 dst = GPU_ONE_MINUS_SRC_ALPHA; break;
    case 3: src = GPU_ZERO;                dst = GPU_ONE_MINUS_SRC_ALPHA; break;
    case 4: src = GPU_SRC_ALPHA;           dst = GPU_ONE; break;
    case 5: src = GPU_ONE;                 dst = GPU_ZERO; break;
    case 6: src = GPU_ONE_MINUS_SRC_ALPHA; dst = GPU_ONE; break;
    }
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, src, dst, GPU_ZERO, GPU_ONE);
    // Skip practically invisible pixels (alpha under 3/255): the graphics chip's time goes on
    // blending pixels, and big glow sprites are mostly near-transparent. Only for modes where
    // such a pixel changes nothing visible (with ONE as the source factor it would).
    if (mode == 0 || mode == 1 || mode == 3 || mode == 4)
        C3D_AlphaTest(true, GPU_GEQUAL, 3);
    else
        C3D_AlphaTest(false, GPU_ALWAYS, 0);
}

typedef struct { float x, y, w, h; } FRect;

static FRect Rect(float x, float y, float w, float h)
{
    FRect r = { x, y, w, h };
    return r;
}

// Draws the source rect (sx1,sy1)-(sx2,sy2) into dst, rotated by `angle` degrees
// counter-clockwise about dst's corner + (px, py), with alpha `alpha`. A source rect given
// backwards is drawn mirrored, as in PTK.
static void Draw(Image *img, float sx1, float sy1, float sx2, float sy2, FRect dst,
                 float angle, float px, float py, bool flipX, bool flipY, float alpha)
{
    Tex3DS_SubTexture sub;
    C2D_Image image;
    C2D_DrawParams params;
    C2D_ImageTint tint;
    u32 color;

    if (img == NULL || !LiveHas(img) || !img->hasTex || !s_frameOpen)
        return;
    if (sx2 < sx1) {
        float t = sx1; sx1 = sx2; sx2 = t;
        flipX = !flipX;
    }
    if (sy2 < sy1) {
        float t = sy1; sy1 = sy2; sy2 = t;
        flipY = !flipY;
    }
    if (dst.w < 0) {
        dst.x += dst.w;
        dst.w = -dst.w;
        px = dst.w - px;
        flipX = !flipX;
    }
    if (dst.h < 0) {
        dst.y += dst.h;
        dst.h = -dst.h;
        py = dst.h - py;
        flipY = !flipY;
    }
    alpha = alpha < 0 ? 0 : alpha > 1 ? 1 : alpha;
    if (alpha <= 0)
        return;

    sub.width = (u16)(sx2 - sx1);
    sub.height = (u16)(sy2 - sy1);
    sub.left = sx1 * img->kx;
    sub.right = sx2 * img->kx;
    sub.top = 1.0f - sy1 * img->ky;
    sub.bottom = 1.0f - sy2 * img->ky;
    image.tex = &img->tex;
    image.subtex = &sub;

    params.pos.x = dst.x + px;
    params.pos.y = dst.y + py;
    params.pos.w = flipX ? -dst.w : dst.w;
    params.pos.h = flipY ? -dst.h : dst.h;
    params.center.x = px;
    params.center.y = py;
    params.depth = 0.5f;
    params.angle = -angle * (float)M_PI / 180.0f;

    if (img->tinted)
        color = C2D_Color32(ToByte(img->r), ToByte(img->g), ToByte(img->b), ToByte(alpha));
    else
        color = C2D_Color32(255, 255, 255, ToByte(alpha));
    C2D_PlainImageTint(&tint, color, 1.0f);
    SetBlend(img->mode);
    C2D_DrawImage(image, &params, &tint);
    s_draws++;
}

void ImgBlitAlphaRect(Image *img, float x1, float y1, float x2, float y2,
                      short destX, short destY, bool flipX, bool flipY)
{
    float w = fabsf(x2 - x1), h = fabsf(y2 - y1);
    Draw(img, x1, y1, x2, y2, Rect(destX, destY, w, h), 0, 0, 0, flipX, flipY,
         img->tinted ? img->a : 1.0f);
}

void ImgBlitRectF(Image *img, float x1, float y1, float x2, float y2,
                  float destX, float destY, bool flipX, bool flipY)
{
    float w = fabsf(x2 - x1), h = fabsf(y2 - y1);
    Draw(img, x1, y1, x2, y2, Rect(destX, destY, w, h), 0, 0, 0, flipX, flipY,
         img->tinted ? img->a : 1.0f);
}

void ImgBlitAlphaRectFx(Image *img, float x1, float y1, float x2, float y2,
                        short destX, short destY, float angle, float zoom, float blend,
                        bool flipX, bool flipY, float centerX, float centerY)
{
    float w = fabsf(x2 - x1), h = fabsf(y2 - y1);
    float px = w / 2 + centerX, py = h / 2 + centerY;

    if (zoom == 0 || blend <= 0)
        return;
    if (zoom < 0) {
        zoom = -zoom;
        angle += 180.0f;
    }
    Draw(img, x1, y1, x2, y2, Rect(destX + px - px * zoom, destY + py - py * zoom, w * zoom, h * zoom),
         angle, px * zoom, py * zoom, flipX, flipY, img->tinted ? img->a * blend : blend);
}

void ImgStretchAlphaRect(Image *img, float sx1, float sy1, float sx2, float sy2,
                         float dx1, float dy1, float dx2, float dy2, float blend, float angle,
                         bool flipX, bool flipY, float centerX, float centerY)
{
    float alpha;

    if (img->tinted)
        alpha = img->a * blend;
    else
        alpha = blend >= 0 ? blend : 1.0f;
    Draw(img, sx1, sy1, sx2, sy2, Rect(dx1, dy1, dx2 - dx1, dy2 - dy1),
         angle, (dx2 - dx1) / 2 + centerX, (dy2 - dy1) / 2 + centerY, flipX, flipY, alpha);
}

static u32 PrimColor(float r, float g, float b, float a)
{
    if (!s_frameOpen)
        return 0;
    SetBlend(1);
    return C2D_Color32(ToByte(r), ToByte(g), ToByte(b), ToByte(a));
}

void DrawRect(float x1, float y1, float x2, float y2, float r, float g, float b, float a)
{
    int ix1 = (int)x1, iy1 = (int)y1, ix2 = (int)x2, iy2 = (int)y2;
    u32 c = PrimColor(r, g, b, a);

    if (!s_frameOpen)
        return;
    C2D_DrawRectSolid((float)(ix1 < ix2 ? ix1 : ix2), (float)(iy1 < iy2 ? iy1 : iy2), 0.5f,
                      (float)abs(ix2 - ix1), (float)abs(iy2 - iy1), c);
}

void DrawLine(float x1, float y1, float x2, float y2, float r, float g, float b, float a)
{
    u32 c = PrimColor(r, g, b, a);
    if (!s_frameOpen)
        return;
    if ((int)x1 == (int)x2 && (int)y1 == (int)y2)
        C2D_DrawRectSolid((float)(int)x1, (float)(int)y1, 0.5f, 2.5f, 2.5f, c);
    else
        C2D_DrawLine((float)(int)x1, (float)(int)y1, c, (float)(int)x2, (float)(int)y2, c, 2.5f, 0.5f);
}

void PlotPixel(float x, float y, float r, float g, float b, float a)
{
    if (!s_frameOpen)
        return;
    C2D_DrawRectSolid((float)(int)x, (float)(int)y, 0.5f, 2.5f, 2.5f, PrimColor(r, g, b, a));
}

// ---------------------------------------------------------------------------------------------
// Input. The game's own controls (the defaults in settings.c) are mapped to the buttons:
//   D-pad / Circle Pad: arrows      A: fire (L-Ctrl) and Enter      B: rocket (L-Shift)
//   X: Space    Y: Tab (profile)    START: P (pause)    SELECT: Escape (back)
//   L+X: F1 (shop: save and quit)    R+X: F2 (shop: save, back to the menu)
//   Touch screen: the mouse (the bottom screen stands for the whole picture)
//   R+SELECT: stretch to the full screen or not
// ---------------------------------------------------------------------------------------------

bool KeyDown(enum EKeyboardLayout key)
{
    PollInput();
    switch (key) {
    case K_VK_LEFT:      return (s_held & KEY_LEFT) != 0;
    case K_VK_RIGHT:     return (s_held & KEY_RIGHT) != 0;
    case K_VK_UP:        return (s_held & KEY_UP) != 0;
    case K_VK_DOWN:      return (s_held & KEY_DOWN) != 0;
    case K_VK_L_CONTROL: return (s_held & KEY_A) && !s_aFromMenu;
    case K_VK_RETURN:    return (s_held & KEY_A) != 0;
    case K_VK_L_SHIFT:   return (s_held & KEY_B) != 0;
    case K_VK_SPACE:     return (s_held & KEY_X) && !(s_held & (KEY_L | KEY_R)) && s_frame - s_textFrame > 2;
    case K_VK_F1:        return (s_held & KEY_X) && (s_held & KEY_L);   // shop: save and quit
    case K_VK_F2:        return (s_held & KEY_X) && (s_held & KEY_R);   // shop: save, back to menu
    case K_VK_TAB:       return (s_held & KEY_Y) != 0;
    case K_VK_P:         return (s_held & KEY_SELECT) && !(s_held & (KEY_L | KEY_R));
    case K_VK_ESCAPE:    return (s_held & KEY_START) != 0;
    default:             return false;
    }
}

int  MouseX(void) { return s_mouseX; }
int  MouseY(void) { return s_mouseY; }
// A tap first moves the pointer and only presses two frames later: the game (as on the PC)
// often selects what's under the pointer while the button is up, then acts on the press.
bool MouseLeft(void) { return s_touching && s_touchAge >= 2; }
bool MouseRight(void) { return false; }
void MouseWarp(int x, int y) { s_mouseX = x; s_mouseY = y; }
void ShowPointer(void) {}
void HidePointer(void) {}
void ClipPointer(bool on) { (void)on; }
bool JoyEnable(char joy) { (void)joy; return false; }
long JoyX(char joy, char hat) { (void)joy; (void)hat; return 0x7fff; }
long JoyY(char joy, char hat) { (void)joy; (void)hat; return 0x7fff; }
bool JoyButton(char joy, long mask) { (void)joy; (void)mask; return false; }

// ---------------------------------------------------------------------------------------------
// Start-up
// ---------------------------------------------------------------------------------------------

int GameMain(void);

// Trace of system events (HOME, sleep), written straight to the SD card so it survives a hang;
// the next start shows it in the log. sdmc:/3ds/warblade/trace.log
#define TRACE_FILE GAME_DIR "/trace.log"

void PortTrace(const char *fmt, ...)
{
    FILE *f = fopen(TRACE_FILE, "a");
    va_list ap;

    if (!f)
        return;
    fprintf(f, "%llu ms: ", (unsigned long long)(svcGetSystemTick() / CPU_TICKS_PER_MSEC));
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static void ShowPreviousTrace(void)
{
    FILE *f = fopen(TRACE_FILE, "r");
    char line[160];

    if (!f)
        return;
    PortLog("-- trace from the last run --\n");
    while (fgets(line, sizeof(line), f))
        PortLog("%s", line);
    PortLog("-- end of trace --\n");
    fclose(f);
    remove(GAME_DIR "/trace-previous.log");
    rename(TRACE_FILE, GAME_DIR "/trace-previous.log");    // kept for copying off the SD card
}

// APT hooks run newest first: one registered before everything else runs last.
static aptHookCookie s_traceLastCookie;
static void TraceLastHook(APT_HookType type, void *param)
{
    (void)param;
    PortTrace("apt hook %d: all hooks done", (int)type);
}

// Saves the settings when the system takes over: the game may be closed from there.
void PortAutoSave(void);
static aptHookCookie s_saveCookie;
static void SaveHook(APT_HookType type, void *param)
{
    (void)param;
    if (type == APTHOOK_ONSUSPEND || type == APTHOOK_ONSLEEP || type == APTHOOK_ONEXIT) {
        PortAutoSave();
        FcFlush();
        PortTrace("apt hook %d: settings saved", (int)type);
    }
}

// Adds text to the log shown on the bottom screen (L+R), wrapping long lines.
void PortLog(const char *fmt, ...)
{
    char buf[512];
    const char *c;
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    for (c = buf; *c; c++) {
        char *line = s_log[(s_logNext + LOG_LINES - 1) % LOG_LINES];
        if (*c == '\r')
            continue;
        if (*c == '\n' || s_logCol >= LOG_WIDTH - 1) {
            s_log[s_logNext][0] = 0;
            s_logNext = (s_logNext + 1) % LOG_LINES;
            s_logCol = 0;
            if (*c == '\n')
                continue;
            line = s_log[(s_logNext + LOG_LINES - 1) % LOG_LINES];
        }
        line[s_logCol++] = *c;
        line[s_logCol] = 0;
    }
}

int main(void)
{
    int result;
    bool isNew = false;

    s_startMs = osGetTime();
    osSetSpeedupEnable(true);
    gfxInitDefault();
    ptmuInit();                 // battery level, for the settings panel
    romfsInit();                // game data built into the .cia, if any
    APT_CheckNew3DS(&isNew);
    if (!EnoughMemory(isNew)) {
        romfsExit();
        ptmuExit();
        gfxExit();
        return 0;
    }
    if (isNew)
        gfxSetWide(true);       // 800x240 top screen (not on the original 2DS)
    s_wide = isNew;
    s_logNext = 1;              // line 0 is the current line
    PortLog("Warblade for 3DS 1.0.2\n");
    PortLog("Memory: mode %lu, limit %lu MB, in use %lu MB, linear %lu MB, heap %lu MB\n",
            (unsigned long)osGetApplicationMemType(), (unsigned long)(s_memMax >> 20),
            (unsigned long)(s_memUsed >> 20), (unsigned long)(__ctru_linear_heap_size >> 20),
            (unsigned long)(__ctru_heap_size >> 20));
    PortLog("A fire/OK  B rocket  X space  Y tab  START back  SELECT pause\n");
    PortLog("Touch screen = mouse.  L+R: this log  ZL: settings panel\n");
    PortLog("R+SELECT: stretch on/off   ZR: trainer\n");
    PortLog("First start converts pictures and sounds: a few minutes.\n\n");
    mkdir(GAME_DIR, 0777);
    mkdir(GAME_DIR "/warblade", 0777);
    if (!FcOpen(CACHE_FILE, CACHE_VER))
        PortLog("Can't open %s: pictures and sounds are converted every time.\n", CACHE_FILE);
    BuildDataIndex();
    ShowPreviousTrace();
    aptHook(&s_traceLastCookie, TraceLastHook, NULL);     // before C3D's hook: runs after it
    aptHook(&s_saveCookie, SaveHook, NULL);

    result = GameMain();

    if (s_aptExit)
        PortTrace("exit: game loop ended");
    if (s_frameOpen && !s_aptExit) {    // closing from HOME: the graphics chip isn't ours to wait on
        C3D_FrameEnd(0);
        s_frameOpen = false;
    }
    ReleaseFreed(true);
    AudioShutdown();
    if (s_aptExit)
        PortTrace("exit: sound closed");
    BottomLight(true);
    // Files still open from the .cia's romfs must be closed before it goes away: exit() closes
    // every open file and crashed on one whose device was already gone ("quit to Windows").
    if (s_pacFd >= 0) {
        close(s_pacFd);
        s_pacFd = -1;
    }
    FcClose();
    fflush(NULL);
    romfsExit();
    if (s_aptExit)
        PortTrace("exit: files closed");
    C2D_Fini();
    C3D_Fini();
    ptmuExit();
    gfxExit();
    if (s_aptExit)
        PortTrace("exit: graphics closed, leaving");
    return result ? 0 : 1;
}
