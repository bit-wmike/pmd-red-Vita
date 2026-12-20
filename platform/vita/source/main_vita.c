/*
 * PS Vita platform layer of the Pokémon Mystery Dungeon: Red Rescue Team port.
 *
 * Video: vita2d, the frame scaled to the full screen height; styles smooth,
 *        sharp (integer pre-scale, then smooth down-scale) and pixel (integer).
 *        Around a game image with borders (pixel style, GBA view) either the
 *        darkened LiveArea background or a bezel graphic is drawn ("Rahmen").
 * Menu:  START + SELECT (view, display, frame, frame rate, controls, quick
 *        save, cheats), saved to settings.ini.
 * Audio: a thread feeding sceAudioOut from a ring buffer (48 kHz stereo).
 * Input: buttons and left stick mapped to the GBA keys.
 * Files: ux0:data/pmd/ - the ROM (any *.gba of the US version), the save
 *        (pmd_red.sav, 128 KiB, compatible with GBA emulators), settings,
 *        quick save, the ROM index and pmdred-log.txt.
 */
#include <psp2/apputil.h>
#include <psp2/audioout.h>
#include <psp2/ctrl.h>
#include <psp2/display.h>
#include <psp2/touch.h>
#include <psp2/io/dirent.h>
#include <psp2/io/devctl.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#include <psp2/rtc.h>
#include <psp2/system_param.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vita2d.h>

#include <pthread.h>
#include <sched.h>

#include "port/port.h"
#include "port/port_text.h"
#include "port/port_assets.h"
#include "port/port_view.h"
#include "port/port_config.h"
#include "port/port_game.h"
#include "port/port_panel.h"
#include "port/port_storage.h"
#include "cpu/mode1.h"

#define DATA_DIR "ux0:data/pmd"
#define SAVE_PATH DATA_DIR "/pmd_red.sav"
/* The log carries the game's name (Mike's rule for all his Vita ports):
 * pmdred-log.txt for this start, pmdred-log_prev.txt for the one before. */
#define LOG_PATH DATA_DIR "/pmdred-log.txt"
#define LOG_PREV_PATH DATA_DIR "/pmdred-log_prev.txt"

#define KEY_A 1
#define KEY_B 2
#define KEY_SELECT 4
#define KEY_START 8
#define KEY_RIGHT 0x10
#define KEY_LEFT 0x20
#define KEY_UP 0x40
#define KEY_DOWN 0x80
#define KEY_R 0x100
#define KEY_L 0x200

unsigned int sceUserMainThreadStackSize = 1 * 1024 * 1024;
/* 96 MiB: the game needs ~55 (ROM 32, text index, file copies); a smaller
 * process also keeps the core dump small enough to be written */
int _newlib_heap_size_user = 96 * 1024 * 1024;

/* ---------------------------------------------------------------- log */

static FILE *sLog;

uint64_t Platform_TimeUs(void)
{
    return sceKernelGetProcessTimeWide();
}

static SceUInt64 sLogStart;
static int sLogMidLine;

/* Every line starts with the time since the start (h:mm:ss.t) and the game
 * frame, so log lines can be matched with crumbs.txt and watchdog.txt. The
 * whole line is formatted first and written with one call (several threads
 * log). */
void Platform_Log(const char *fmt, ...)
{
    char buf[1024];
    int n = 0, len;
    va_list ap;
    if (!sLog)
        return;
    if (!sLogMidLine) {
        unsigned t = (unsigned)((sceKernelGetProcessTimeWide() - sLogStart) / 100000); /* 0.1 s */
        n = snprintf(buf, sizeof(buf), "%u:%02u:%02u.%u f%-6u ", t / 36000, t / 600 % 60, t / 10 % 60, t % 10,
                     (unsigned)Port_FrameCounter());
    }
    va_start(ap, fmt);
    len = vsnprintf(buf + n, sizeof(buf) - n, fmt, ap);
    va_end(ap);
    if (len < 0)
        len = 0;
    n += len;
    if (n >= (int)sizeof(buf)) {
        n = sizeof(buf) - 1;
        buf[n - 1] = '\n';
    }
    sLogMidLine = n > 0 && buf[n - 1] != '\n';
    fwrite(buf, 1, n, sLog);
    fflush(sLog);
}

/* Watchdog (see WatchdogThread): a game frame beat, the port menus pause it,
 * and the last platform call entered by the game thread. */
static volatile unsigned sWdBeat;
static SceUID sMainThread = -1;
static volatile int sWdPause;
static const char *volatile sWdWhere = "start";

/* -------------------------------------------------------------- video */

static vita2d_texture *sTex;
static vita2d_texture *sSharp;
static vita2d_pgf *sFont;
/* The frame around a game image with borders: the LiveArea background of
 * the VPK (drawn darkened) and the 9-slice bezel (platform/vita/assets/
 * bezel.png, made by tools/make_bezel.py). The VPK build converts both to
 * raw RGBA files (tools/png2raw.py: the SDK's vita2d has no PNG loader).
 * Either may be NULL when its file is missing. */
static vita2d_texture *sArtwork;
static vita2d_texture *sBezel;

#define SHARP_K 3

#define ARTWORK_PATH "app0:assets/bg.raw"
#define BEZEL_PATH "app0:assets/bezel.raw"
#define ARTWORK_TINT RGBA8(100, 100, 100, 255) /* ~40 % brightness */
#define BEZEL_BORDER 48  /* width of the bezel ring (corner size in bezel.png) */
#define BEZEL_CENTER 16  /* the opening in the middle of bezel.png */
#define BEZEL_SHELL RGBA8(40, 41, 46, 255) /* the flat colour the ring fades into */

/* Loads a raw RGBA texture written by png2raw.py ('PRAW', u32 w, u32 h,
 * then R,G,B,A bytes per pixel) straight into a vita2d texture. */
static vita2d_texture *LoadRawTexture(const char *path)
{
    unsigned char head[12];
    unsigned w, h, y;
    vita2d_texture *tex;
    unsigned char *dst;
    FILE *f = fopen(path, "rb");
    if (!f) {
        Platform_Log("video: %s not found\n", path);
        return NULL;
    }
    if (fread(head, 1, sizeof(head), f) != sizeof(head) || memcmp(head, "PRAW", 4) != 0) {
        Platform_Log("video: %s is not a raw texture\n", path);
        fclose(f);
        return NULL;
    }
    w = head[4] | head[5] << 8 | head[6] << 16 | (unsigned)head[7] << 24;
    h = head[8] | head[9] << 8 | head[10] << 16 | (unsigned)head[11] << 24;
    if (w == 0 || h == 0 || w > 2048 || h > 2048 ||
        !(tex = vita2d_create_empty_texture_format(w, h, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR))) {
        Platform_Log("video: %s: bad size %ux%u\n", path, w, h);
        fclose(f);
        return NULL;
    }
    dst = (unsigned char *)vita2d_texture_get_datap(tex);
    for (y = 0; y < h; y++) {
        if (fread(dst + y * vita2d_texture_get_stride(tex), 1, (size_t)w * 4, f) != (size_t)w * 4) {
            Platform_Log("video: %s is truncated\n", path);
            vita2d_free_texture(tex);
            fclose(f);
            return NULL;
        }
    }
    fclose(f);
    return tex;
}

static void VideoInit(void)
{
    vita2d_init();
    vita2d_set_clear_color(RGBA8(0, 0, 0, 255));
    vita2d_set_vblank_wait(0); /* paced by WaitDue() */
    sTex = vita2d_create_empty_texture_format(PORT_VIEW_MAX_W, PORT_VIEW_MAX_H, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR);
    sSharp = vita2d_create_empty_texture_rendertarget(PORT_VIEW_MAX_W * SHARP_K, PORT_VIEW_MAX_H * SHARP_K,
                                                       SCE_GXM_TEXTURE_FORMAT_A8B8G8R8);
    sFont = vita2d_load_default_pgf();
    sArtwork = LoadRawTexture(ARTWORK_PATH);
    if (sArtwork)
        vita2d_texture_set_filters(sArtwork, SCE_GXM_TEXTURE_FILTER_LINEAR, SCE_GXM_TEXTURE_FILTER_LINEAR);
    sBezel = LoadRawTexture(BEZEL_PATH);
    if (sBezel && (vita2d_texture_get_width(sBezel) != 2 * BEZEL_BORDER + BEZEL_CENTER ||
                   vita2d_texture_get_height(sBezel) != 2 * BEZEL_BORDER + BEZEL_CENTER)) {
        Platform_Log("video: bezel.raw has the wrong size %ux%u\n", vita2d_texture_get_width(sBezel),
                     vita2d_texture_get_height(sBezel));
        vita2d_free_texture(sBezel);
        sBezel = NULL;
    }
    if (sBezel)
        vita2d_texture_set_filters(sBezel, SCE_GXM_TEXTURE_FILTER_POINT, SCE_GXM_TEXTURE_FILTER_POINT);
    Platform_Log("video: artwork %s, bezel %s\n", sArtwork ? "loaded" : "missing (black)", sBezel ? "loaded" : "missing (plain)");
}

/* Fills the screen around the game rectangle (gx, gy, gw, gh) according to
 * gPortConfig.frame. Called right after the clear, before the game is drawn;
 * nothing is drawn over the game image itself. One texture draw for the
 * artwork, nine for the bezel - no per-pixel work. */
static void DrawFrame(float gx, float gy, float gw, float gh)
{
    if (gw >= 959.0f && gh >= 543.0f)
        return; /* the game fills the screen */
    if (gPortConfig.frame == PORT_FRAME_ARTWORK) {
        if (sArtwork)
            vita2d_draw_texture_tint_scale(sArtwork, 0, 0, 960.0f / vita2d_texture_get_width(sArtwork),
                                           544.0f / vita2d_texture_get_height(sArtwork), ARTWORK_TINT);
    } else if (gPortConfig.frame == PORT_FRAME_BEZEL) {
        const float b = BEZEL_BORDER, c = BEZEL_CENTER;
        vita2d_draw_rectangle(0, 0, 960, 544, BEZEL_SHELL);
        if (!sBezel)
            return;
        /* corners at 1:1 ... */
        vita2d_draw_texture_part(sBezel, gx - b, gy - b, 0, 0, b, b);
        vita2d_draw_texture_part(sBezel, gx + gw, gy - b, b + c, 0, b, b);
        vita2d_draw_texture_part(sBezel, gx - b, gy + gh, 0, b + c, b, b);
        vita2d_draw_texture_part(sBezel, gx + gw, gy + gh, b + c, b + c, b, b);
        /* ... and the edges stretched along the game rectangle */
        vita2d_draw_texture_part_scale(sBezel, gx, gy - b, b, 0, c, b, gw / c, 1.0f);
        vita2d_draw_texture_part_scale(sBezel, gx, gy + gh, b, b + c, c, b, gw / c, 1.0f);
        vita2d_draw_texture_part_scale(sBezel, gx - b, gy, 0, b, b, c, 1.0f, gh / c);
        vita2d_draw_texture_part_scale(sBezel, gx + gw, gy, b + c, b, b, c, 1.0f, gh / c);
    }
}

static int sCatchup; /* frames computed but not drawn (pacing) */

/* Frame statistics (log and corner display). Work = from the end of one
 * present to the start of the next: game logic + rendering of a frame,
 * without the wait for the vblank. */
static SceUInt64 sLastPresentEnd;

static int FreeMemKiB(void)
{
    SceKernelFreeMemorySizeInfo info;
    info.size = sizeof(info);
    if (sceKernelGetFreeMemorySize(&info) < 0)
        return -1;
    return info.size_user / 1024;
}

static const char *SceneName(int scene)
{
    static const char *const names[] = {"GBA picture (title/menu)", "dungeon", "ground", "world map", "friend areas"};
    return scene >= 0 && scene < 5 ? names[scene] : "?";
}

/* Free space on ux0: (core dumps and saves need room). */
static int FreeDiskMiB(void)
{
    struct {
        SceUInt64 maxSize, freeSize;
        SceSize clusterSize;
        void *unk;
    } info;
    void *ptr = &info;
    memset(&info, 0, sizeof(info));
    if (sceIoDevctl("ux0:", 0x3001, &ptr, sizeof(void *), NULL, 0) < 0)
        return -1;
    return (int)(info.freeSize / (1024 * 1024));
}

static void BatteryText(char *buf, int size)
{
    int temp = scePowerGetBatteryTemp();
    snprintf(buf, size, "%d%% (%s%s, %d min left, %d.%d C, %d mV)", scePowerGetBatteryLifePercent(),
             scePowerIsPowerOnline() ? "external power" : "on battery", scePowerIsBatteryCharging() ? ", charging" : "",
             scePowerGetBatteryLifeTime(), temp / 100, (temp < 0 ? -temp : temp) / 10 % 10, scePowerGetBatteryVolt());
}

/* [sys]: clocks, memory, storage, battery (start and every status). */
static void LogSys(const char *what)
{
    char bat[96];
    BatteryText(bat, sizeof(bat));
    Platform_Log("[sys] %s: clocks CPU %d MHz, bus %d MHz, GPU %d MHz, GPU xbar %d MHz; free mem %d KiB, ux0 free %d MiB; "
                 "battery %s\n",
                 what, scePowerGetArmClockFrequency(), scePowerGetBusClockFrequency(), scePowerGetGpuClockFrequency(),
                 scePowerGetGpuXbarClockFrequency(), FreeMemKiB(), FreeDiskMiB(), bat);
}

/* All settings in one line (the keys of settings.ini). */
static void LogSettings(const char *why)
{
    static char text[4096];
    int n = Port_ConfigWrite(text, sizeof(text)), i;
    for (i = 0; i < n; i++)
        if (text[i] == '\n')
            text[i] = ' ';
    text[n > 0 ? n : 0] = 0;
    Platform_Log("[settings] %s: %s\n", why, text);
}

/* Scene and floor changes (on-screen messages: [event] in Port_ShowMessage). */
static int sLogScene = -1, sLogW, sLogH, sLogDungeon = -1, sLogFloor = -1;

static void LogEvents(void)
{
    const struct PortPanel *p = Port_PanelGet();
    int scene = Port_ViewScene(), w = Port_ViewWidth(), h = Port_ViewHeight();
    if (scene != sLogScene || w != sLogW || h != sLogH) {
        Platform_Log("[scene] %s, picture %dx%d\n", SceneName(scene), w, h);
        sLogScene = scene;
        sLogW = w;
        sLogH = h;
    }
    if (p && p->inDungeon && (p->dungeon != sLogDungeon || p->floor != sLogFloor)) {
        Platform_Log("[dungeon] %s %s (dungeon %d, floor %d of %d), HP %d/%d, belly %d, bag %d/%d, jobs here %d\n",
                     p->dungeonName, p->floorText, p->dungeon, p->floor, p->floorCount, p->hp, p->maxHp, p->belly,
                     p->bagCount, p->bagMax, p->jobsHere);
        sLogDungeon = p->dungeon;
        sLogFloor = p->floor;
    } else if (p && !p->inDungeon && sLogDungeon >= 0) {
        Platform_Log("[dungeon] left\n");
        sLogDungeon = sLogFloor = -1;
    }
}

/* Statistics: a status line every 30 s, a hitch line for each frame that
 * took more than twice its budget (at most 12 per status interval). The
 * corner display uses the figures of the last second. */
#define STATUS_US 30000000ull
#define HITCHES_PER_STATUS 12
static SceUInt64 sStT0, sStWork, sStWorkMax, sSecT0, sSecWork;
static int sStFrames, sStHitch, sStHitchLogged, sStLate;
static int sSecFrames;
static float sStFpsMin = 1000.0f;
static float sCornerFps, sCornerCpu; /* last second */

static void LogStatus(SceUInt64 now)
{
    const struct PortPanel *p = Port_PanelGet();
    double secs = (now - sStT0) / 1000000.0;
    unsigned up = (unsigned)((now - sLogStart) / 1000000);
    char bat[96];
    BatteryText(bat, sizeof(bat));
    Platform_Log("[status] up %u:%02u:%02u | %s, play time %s, money %d, bag %d/%d, jobs %d | fps avg %.1f min %.1f, "
                 "%d not drawn | frame avg %.1f max %.1f ms, render avg %.1f ms | cpu %.0f%% | free mem %d KiB | "
                 "battery %s\n",
                 up / 3600, up / 60 % 60, up % 60, SceneName(sLogScene), p ? p->playTime : "?", p ? p->money : 0,
                 p ? p->bagCount : 0, p ? p->bagMax : 0, p ? p->jobCount : 0, secs > 0 ? sStFrames / secs : 0.0,
                 sStFpsMin < 1000.0f ? sStFpsMin : 0.0f, sStLate, sStFrames ? sStWork / 1000.0 / sStFrames : 0.0,
                 sStWorkMax / 1000.0, Port_ProfileAverageUs(PORT_PROF_RENDER) / 1000.0,
                 secs > 0 ? sStWork / 10000.0 / secs : 0.0, FreeMemKiB(), bat);
    if (sStHitch)
        Platform_Log("[status] %d hitches (%d not listed)\n", sStHitch, sStHitch - sStHitchLogged);
    sStT0 = now;
    sStWork = sStWorkMax = 0;
    sStFrames = sStHitch = sStHitchLogged = sStLate = 0;
    sStFpsMin = 1000.0f;
}

static void PerfFrame(SceUInt64 start)
{
    SceUInt64 work, budget = gPortConfig.frameRate30 ? 33333 : 16667;
    LogEvents();
    if (!sStT0)
        sStT0 = sSecT0 = start;
    if (!sLastPresentEnd)
        return;
    work = start - sLastPresentEnd;
    if (work >= 1000000) {
        Platform_Log("[pause] %.1f s without a frame (port menu, job overview, loading or suspend)\n", work / 1000000.0);
        /* not counted: the statistics are about play */
        sStT0 = sSecT0 = start;
        sSecFrames = 0;
        sSecWork = 0;
        return;
    }
    sStFrames++;
    sStWork += work;
    if (work > sStWorkMax)
        sStWorkMax = work;
    if (work > 2 * budget) {
        sStHitch++;
        if (sStHitchLogged < HITCHES_PER_STATUS) {
            sStHitchLogged++;
            Platform_Log("[hitch] %.1f ms (budget %.1f ms), render avg %.2f ms | %s%s\n", work / 1000.0, budget / 1000.0,
                         Port_ProfileAverageUs(PORT_PROF_RENDER) / 1000.0, SceneName(sLogScene),
                         Port_TurboActive() ? ", fast forward" : "");
        }
    }
    sSecFrames++;
    sSecWork += work;
    if (start - sSecT0 >= 1000000) {
        double secs = (start - sSecT0) / 1000000.0;
        sCornerFps = (float)(sSecFrames / secs);
        sCornerCpu = (float)(sSecWork / 10000.0 / secs);
        if (sCornerFps < sStFpsMin)
            sStFpsMin = sCornerFps;
        sSecT0 = start;
        sSecFrames = 0;
        sSecWork = 0;
    }
    sStLate += sCatchup;
    sCatchup = 0;
    if (start - sStT0 >= STATUS_US) {
        LogStatus(start);
        LogSys("every 30 s");
    }
}

/* The corner display (port menu "Eckanzeige FPS / CPU / Akku"): small,
 * half transparent, top left of the screen. */
static void SaveReport(void);
static void SaveFlush(void);

static void DrawPerfCorner(void)
{
    char buf[64];
    int bat = scePowerGetBatteryLifePercent();
    if (!gPortConfig.perfCorner)
        return;
    snprintf(buf, sizeof(buf), "%.0f FPS  CPU %.0f%%  Akku %d%%%s", sCornerFps, sCornerCpu, bat,
             scePowerIsBatteryCharging() ? "+" : "");
    vita2d_draw_rectangle(0, 0, vita2d_pgf_text_width(sFont, 0.6f, buf) + 8, 15, RGBA8(0, 0, 0, 110));
    vita2d_pgf_draw_text(sFont, 4, 12, RGBA8(255, 255, 255, 170), 0.6f, buf);
}

/* Frame pacing: logic frame n is due at display vblank sAnchorVcount + n.
 * When the game runs late, frames are computed without drawing (at most two
 * in a row) so the game keeps its speed; after a long stall (loading, menu)
 * the schedule is re-anchored instead of catching up. */
static unsigned sAnchorVcount, sAnchorFrame;
static int sAnchored, sSkipRun;

/* sceDisplayGetVcount counts in 16 bits: it wraps every 65536 vblanks
 * (~18.2 min; Vita3K masks it with 0xFFFF as well). Up to 0.1.22 the
 * difference was taken in 32 bits: after the wrap every frame was ~65536
 * vblanks early and WaitDue() waited forever - the freeze of run8 (frame
 * 71859) and the watchdog crashes of run9/run10 (frames 74685, 78115),
 * all after ~20 min. The difference is taken modulo 65536 now (the
 * schedule is re-anchored long before it could drift 32768 vblanks). */
static int FrameLate(void)
{
    unsigned due = sAnchorVcount + (Port_FrameCounter() - sAnchorFrame);
    return (int)(int16_t)(uint16_t)((unsigned)sceDisplayGetVcount() - due);
}

static void Reanchor(void)
{
    sAnchorVcount = sceDisplayGetVcount();
    sAnchorFrame = Port_FrameCounter();
    sAnchored = 1;
}

int Platform_PaceAllowsRender(void)
{
    int late;
    if (Port_TurboActive()) {
        /* fast forward: draw every fourth frame, never wait */
        sAnchored = 0;
        return (Port_FrameCounter() & 3) == 0;
    }
    if (!sAnchored)
        Reanchor();
    late = FrameLate();
    if (late > 8) {
        Reanchor();
        late = 0;
    }
    if (late >= (gPortConfig.frameRate30 ? 3 : 2) && sSkipRun < 2) {
        sSkipRun++;
        sCatchup++;
        return 0;
    }
    sSkipRun = 0;
    return 1;
}

static void WaitDue(void)
{
    int n;
    if (Port_TurboActive())
        return;
    /* at most a few vblanks: a frame is never due further ahead, so a
     * longer wait means the schedule is broken - start a new one */
    for (n = 0; FrameLate() < 0; n++) {
        if (n >= 8) {
            Platform_Log("[pace] frame %u still early after %d vblanks (vcount %d, anchor %u/%u): re-anchored\n",
                         (unsigned)Port_FrameCounter(), n, sceDisplayGetVcount(), sAnchorVcount, sAnchorFrame);
            Reanchor();
            break;
        }
        sceDisplayWaitVblankStart();
    }
}


/* ------------------------------------------------------------ panels */

/* Panels in the screen's margins beside the game image (settings
 * "side_panels"): right the clock, play time and the dungeon's status,
 * left the floor bar of the dungeon with the floors of accepted jobs. The
 * data comes from port/port_panel.c (filled at VBlank on this thread). A
 * short tap on the left margin opens the job overview (RunJobOverview). */
#define FLOOR_WINDOW 25 /* deeper dungeons: the floor bar shows 25 floors around the current one */
#define FLOOR_MORE_H 16  /* a summary row for the floors outside that window */
#define PANEL_MIN_W 44 /* narrower margins: no panels (smooth/sharp fill the width) */
#define PANEL_BG RGBA8(0, 0, 0, 150)
#define PANEL_TEXT RGBA8(235, 235, 235, 255)
#define PANEL_DIM RGBA8(150, 150, 150, 255)
#define PANEL_HEAD RGBA8(255, 205, 90, 255)
#define PANEL_OPEN RGBA8(255, 140, 40, 255)
#define PANEL_DONE RGBA8(90, 220, 90, 255)
#define PANEL_ITEM RGBA8(250, 220, 70, 255)
/* three text sizes in the frame: labels, values, the large figures */
#define PANEL_SMALL 0.65f
#define PANEL_MEDIUM 0.85f
#define PANEL_LARGE 1.2f

static float sGameX, sGameY, sGameW = 960, sGameH = 544; /* the game image on screen (last DrawGame) */

/* Text centred in [x, x+w) with its baseline at y, scaled down to fit. */
static void PanelText(float x, float w, int y, unsigned color, float scale, const char *text)
{
    int tw = vita2d_pgf_text_width(sFont, scale, text);
    if (tw > w - 2 && tw > 0) {
        scale *= (w - 2) / tw;
        tw = vita2d_pgf_text_width(sFont, scale, text);
    }
    vita2d_pgf_draw_text(sFont, (int)(x + (w - tw) / 2), y, color, scale, text);
}

static void DrawCheck(float x, float y, float s, unsigned color)
{
    /* a tick in the box (x, y, s, s), two pixels thick */
    float i;
    for (i = 0; i < 2; i++) {
        vita2d_draw_line(x + s * 0.12f, y + s * 0.55f + i, x + s * 0.4f, y + s * 0.85f + i, color);
        vita2d_draw_line(x + s * 0.4f, y + s * 0.85f + i, x + s * 0.9f, y + s * 0.15f + i, color);
    }
}

static void DrawRightPanel(const struct PortPanel *p, float x, float w)
{
    char buf[48];
    int y = 34;
    vita2d_draw_rectangle(x + 3, 4, w - 6, 536, PANEL_BG);
    x += 3;
    w -= 6;
    PanelText(x, w, y, PANEL_TEXT, PANEL_LARGE, p->clock);
    y += 22;
    PanelText(x, w, y, PANEL_DIM, PANEL_MEDIUM, p->playTime);
    y += 30;
    if (p->inDungeon) {
        /* the dungeon's name is in the frame above the game, the floor in
         * the floor bar on the left, the items in the frame below (Mike:
         * the narrow side frames need large text on the Vita's screen) */
        vita2d_draw_rectangle(x + 4, y - 12, w - 8, 1, PANEL_DIM);
        y += 8;
        if (p->maxBelly > 0) {
            PanelText(x, w, y, PANEL_DIM, PANEL_SMALL, "Magen");
            y += 22;
            snprintf(buf, sizeof(buf), "%d", p->belly);
            PanelText(x, w, y, p->belly * 5 <= p->maxBelly ? PANEL_OPEN : PANEL_TEXT, PANEL_LARGE, buf);
            y += 18;
            snprintf(buf, sizeof(buf), "/%d", p->maxBelly);
            PanelText(x, w, y, PANEL_DIM, PANEL_SMALL, buf);
            y += 32;
        }
        if (p->weather[0]) {
            PanelText(x, w, y, PANEL_DIM, PANEL_SMALL, "Wetter");
            y += 22;
            PanelText(x, w, y, PANEL_TEXT, PANEL_MEDIUM, p->weather);
            y += 30;
        }
    }
}

/* One row in the frame below the game: throw item (L+R) with what is left
 * of it in the bag, the leader's held item and the bag's fill, each as a
 * dim label and a bright value, centred and scaled to the width. */
static void DrawBottomBar(const struct PortPanel *p)
{
    char vals[3][64];
    const char *labels[3] = {"Werfen ", "Gehalten ", "Beutel "};
    unsigned colors[3];
    float y0 = sGameY + sGameH, h = 544.0f - y0, scale = 1.0f, total = 0, x;
    int k, gap;
    if (h < 20 || !p->inDungeon) /* throw/held items matter in dungeons only */
        return;
    if (p->setItem > 0)
        snprintf(vals[0], sizeof(vals[0]), p->setCount > 1 ? "%s x%d" : "%s", p->setName, p->setCount);
    else
        snprintf(vals[0], sizeof(vals[0]), "-");
    if (p->heldItem > 0)
        snprintf(vals[1], sizeof(vals[1]), p->heldCount > 1 ? "%s x%d" : "%s", p->heldName, p->heldCount);
    else
        snprintf(vals[1], sizeof(vals[1]), "-");
    snprintf(vals[2], sizeof(vals[2]), "%d/%d", p->bagCount, p->bagMax);
    colors[0] = p->setSticky ? PANEL_OPEN : PANEL_TEXT;
    colors[1] = p->heldSticky ? PANEL_OPEN : PANEL_TEXT;
    colors[2] = p->bagCount >= p->bagMax ? PANEL_OPEN : p->bagCount >= p->bagMax - 2 ? PANEL_HEAD : PANEL_TEXT;
    for (;;) {
        gap = (int)(36 * scale);
        total = 0;
        for (k = 0; k < 3; k++)
            total += vita2d_pgf_text_width(sFont, scale, labels[k]) + vita2d_pgf_text_width(sFont, scale, vals[k]);
        total += 2 * gap;
        if (total <= sGameW - 16 || scale <= 0.6f)
            break;
        scale -= 0.05f;
    }
    vita2d_draw_rectangle(sGameX + (sGameW - total) / 2 - 12, y0 + 3, total + 24, h - 6, PANEL_BG);
    x = sGameX + (sGameW - total) / 2;
    for (k = 0; k < 3; k++) {
        int base = (int)(y0 + h / 2 + 8 * scale);
        vita2d_pgf_draw_text(sFont, (int)x, base, PANEL_DIM, scale, labels[k]);
        x += vita2d_pgf_text_width(sFont, scale, labels[k]);
        vita2d_pgf_draw_text(sFont, (int)x, base, colors[k], scale, vals[k]);
        x += vita2d_pgf_text_width(sFont, scale, vals[k]) + gap;
    }
}

/* The marks of floors first..last (hidden by the floor window) as one
 * summary row: an orange dot when a job there is open, else a tick when one
 * is done, the range as text. */
static void DrawHiddenFloors(const struct PortPanel *p, float x, float w, float y, int first, int last)
{
    char buf[16];
    int f, open = 0, done = 0;
    for (f = first; f <= last; f++) {
        open |= p->floorMarks[f] & PORT_FLOOR_OPEN;
        done |= p->floorMarks[f] & PORT_FLOOR_DONE;
    }
    snprintf(buf, sizeof(buf), first == last ? "%d" : "%d-%d", first, last);
    vita2d_draw_rectangle(x + 4, y, w - 8, FLOOR_MORE_H - 2, RGBA8(30, 30, 38, 200));
    vita2d_pgf_draw_text(sFont, (int)x + 7, (int)y + 12, PANEL_DIM, 0.6f, buf);
    if (open)
        vita2d_draw_fill_circle(x + w - 9, y + (FLOOR_MORE_H - 2) / 2.0f, 4, PANEL_OPEN);
    else if (done)
        DrawCheck(x + w - 14, y + 1, 10, PANEL_DONE);
}

static void DrawFloorBar(const struct PortPanel *p, float x, float w)
{
    char buf[16];
    int n = p->floorCount, f, top = 46, bottom = 482, first, last, cur = p->floor;
    float rowH, avail;
    PanelText(x, w, 30, PANEL_HEAD, PANEL_SMALL, "Ebenen");
    if (p->floorMarks[0]) {
        /* an item to find: anywhere in the dungeon */
        vita2d_pgf_draw_text(sFont, (int)x + 6, 518 - 22, PANEL_TEXT, PANEL_SMALL, "Item");
        if (p->floorMarks[0] & PORT_FLOOR_OPEN) {
            vita2d_draw_fill_circle(x + w - 9, 518 - 27, 5, PANEL_OPEN);
        } else if (p->floorMarks[0] & PORT_FLOOR_DONE) {
            DrawCheck(x + w - 15, 518 - 33, 11, PANEL_DONE);
        } else {
            vita2d_draw_fill_circle(x + w - 9, 518 - 27, 5, PANEL_DIM);
            vita2d_draw_fill_circle(x + w - 9, 518 - 27, 3, RGBA8(20, 20, 20, 255));
        }
    }
    if (n > PORT_PANEL_FLOORS)
        n = PORT_PANEL_FLOORS;
    if (n < 1)
        return;
    if (cur > n)
        cur = n;
    /* deep dungeons (Mike: up to 99 floors): a window of FLOOR_WINDOW floors
     * around the current one, the floors above and below as summary rows */
    first = 1;
    last = n;
    if (n > FLOOR_WINDOW) {
        first = (cur < 1 ? 1 : cur) - FLOOR_WINDOW / 2;
        if (first < 1)
            first = 1;
        if (first > n - FLOOR_WINDOW + 1)
            first = n - FLOOR_WINDOW + 1;
        last = first + FLOOR_WINDOW - 1;
    }
    {
        /* the summary rows go where those floors would be: above the bar for
         * the floors nearer the entrance (going down), below for deeper ones */
        int nearLo = first > 1, nearHi = last < n;
        int topRow = p->stairsUp ? nearHi : nearLo, bottomRow = p->stairsUp ? nearLo : nearHi;
        if (topRow) {
            if (p->stairsUp)
                DrawHiddenFloors(p, x, w, (float)top, last + 1, n);
            else
                DrawHiddenFloors(p, x, w, (float)top, 1, first - 1);
            top += FLOOR_MORE_H;
        }
        if (bottomRow) {
            bottom -= FLOOR_MORE_H;
            if (p->stairsUp)
                DrawHiddenFloors(p, x, w, (float)bottom + 1, 1, first - 1);
            else
                DrawHiddenFloors(p, x, w, (float)bottom + 1, last + 1, n);
        }
    }
    avail = (float)(bottom - top);
    rowH = avail / (last - first + 1);
    if (rowH > 36)
        rowH = 36;
    for (f = first; f <= last; f++) {
        /* deeper is lower: floor 1 at the top going down, at the bottom going up */
        int slot = p->stairsUp ? last - f : f - first;
        float ry = top + slot * rowH, rh = rowH > 3 ? rowH - 1 : rowH;
        unsigned fill = f == cur ? RGBA8(250, 200, 70, 230) : f < cur ? RGBA8(90, 90, 100, 200) : RGBA8(45, 45, 55, 200);
        float mx = x + w - 13;
        vita2d_draw_rectangle(x + 4, ry, w - 8, rh, fill);
        if (rowH >= 11 && (last - first < 30 || f == 1 || f == cur || f % 5 == 0)) {
            snprintf(buf, sizeof(buf), "%d", f);
            vita2d_pgf_draw_text(sFont, (int)x + 7, (int)(ry + rh / 2 + 5 * (rowH >= 16 ? 1.0f : 0.7f)),
                                 f == cur ? RGBA8(20, 20, 20, 255) : PANEL_TEXT, rowH >= 16 ? PANEL_SMALL : 0.6f, buf);
        }
        if (p->floorMarks[f] & PORT_FLOOR_OPEN) {
            if (rowH >= 8)
                vita2d_draw_fill_circle(mx + 4, ry + rh / 2, rowH >= 14 ? 5.0f : 3.0f, PANEL_OPEN);
            else
                vita2d_draw_rectangle(x + w - 10, ry, 6, rh, PANEL_OPEN);
        } else if (p->floorMarks[f] & PORT_FLOOR_DONE) {
            if (rowH >= 10)
                DrawCheck(mx - 1, ry + rh / 2 - 5, 11, PANEL_DONE);
            else
                vita2d_draw_rectangle(x + w - 10, ry, 6, rh, PANEL_DONE);
        } else if (p->floorMarks[f] & PORT_FLOOR_INACTIVE) {
            /* a job here that is not taken in the job list: a grey ring */
            if (rowH >= 8) {
                vita2d_draw_fill_circle(mx + 4, ry + rh / 2, rowH >= 14 ? 5.0f : 3.0f, PANEL_DIM);
                vita2d_draw_fill_circle(mx + 4, ry + rh / 2, rowH >= 14 ? 3.0f : 1.5f, fill | 0xFF000000u);
            }
        }
    }
    /* the current floor: a marker beside the bar */
    if (cur >= first && cur <= last) {
        int slot = p->stairsUp ? last - cur : cur - first;
        float cy = top + slot * rowH + (rowH - 1) / 2;
        vita2d_draw_rectangle(x, cy - 3, 3, 6, RGBA8(250, 200, 70, 255));
    }
}

static void DrawLeftPanel(const struct PortPanel *p, float x, float w)
{
    char buf[32];
    vita2d_draw_rectangle(x + 3, 4, w - 6, 536, PANEL_BG);
    x += 3;
    w -= 6;
    if (p->inDungeon) {
        DrawFloorBar(p, x, w);
    } else {
        int i, open = 0, done = 0, y = 30;
        for (i = 0; i < p->jobCount; i++) {
            if (p->jobs[i].status == PORT_JOBST_OPEN || p->jobs[i].status == PORT_JOBST_ITEM)
                open++;
            else if (p->jobs[i].status != PORT_JOBST_SUSPENDED)
                done++;
        }
        PanelText(x, w, y, PANEL_HEAD, PANEL_SMALL, "Jobs");
        y += 30;
        snprintf(buf, sizeof(buf), "%d/8", p->jobCount);
        PanelText(x, w, y, PANEL_TEXT, PANEL_MEDIUM, buf);
        y += 30;
        if (open) {
            vita2d_draw_fill_circle(x + 12, y - 5, 5, PANEL_OPEN);
            snprintf(buf, sizeof(buf), "%d", open);
            vita2d_pgf_draw_text(sFont, (int)x + 24, y, PANEL_TEXT, PANEL_MEDIUM, buf);
            y += 24;
        }
        if (done) {
            DrawCheck(x + 6, y - 11, 12, PANEL_DONE);
            snprintf(buf, sizeof(buf), "%d", done);
            vita2d_pgf_draw_text(sFont, (int)x + 24, y, PANEL_TEXT, PANEL_MEDIUM, buf);
        }
    }
    /* tapping the left frame opens the job overview (explained in the port
     * menu; the label that stood here was too small to read) */
}

/* After the game image: the panels when both margins are wide enough. */
static void DrawPanels(void)
{
    const struct PortPanel *p = Port_PanelGet();
    float left = sGameX, right = 960.0f - (sGameX + sGameW);
    int on = gPortConfig.sidePanels && left >= PANEL_MIN_W && right >= PANEL_MIN_W;
    Port_PanelEnable(on);
    gPortPanelsVisible = on;
    if (!on || p->serial == 0)
        return;
    DrawLeftPanel(p, 0, left);
    DrawRightPanel(p, sGameX + sGameW, right);
    DrawBottomBar(p);
    if (p->inDungeon && p->dungeonName[0] && sGameY >= 20) {
        /* the dungeon's name centred in the frame above the game (room for
         * the long names of later dungeons), followed by the next open job
         * here: the lowest floor at or below the current one (Mike) */
        float scale = sGameY >= 30 ? PANEL_MEDIUM : PANEL_SMALL;
        char line[200];
        const struct PortPanelJob *best = NULL;
        int k, tw;
        for (k = 0; k < p->jobCount && k < PORT_PANEL_JOBS; k++) {
            const struct PortPanelJob *j = &p->jobs[k];
            if (!j->here || j->status != PORT_JOBST_OPEN)
                continue;
            if (best == NULL || (j->floor >= p->floor && (best->floor < p->floor || j->floor < best->floor)))
                best = j;
        }
        if (best != NULL)
            snprintf(line, sizeof(line), "%s   \xc2\xb7   Job %s: %s", p->dungeonName,
                     best->floorText[0] ? best->floorText : "-", best->what);
        else
            snprintf(line, sizeof(line), "%s", p->dungeonName);
        while ((tw = vita2d_pgf_text_width(sFont, scale, line)) > sGameW - 24 && scale > 0.55f)
            scale -= 0.05f;
        int tx = (int)(sGameX + (sGameW - tw) / 2);
        vita2d_draw_rectangle((float)tx - 10, 3, (float)tw + 20, sGameY - 6, PANEL_BG);
        vita2d_pgf_draw_text(sFont, tx, (int)(sGameY / 2 + 8 * scale), PANEL_HEAD, scale, line);
    }
}

static int sLastW = 240, sLastH = 160, sLastZoom = 160;

static void DrawGame(void)
{
    int width = sLastW, height = sLastH;
    float scale = 544.0f / sLastZoom;
    float dx, dy;

    if (gPortConfig.displayStyle == PORT_STYLE_PIXEL) {
        int k = 544 / sLastZoom;
        scale = (float)(k < 1 ? 1 : k);
    }
    dx = (float)(int)((960.0f - width * scale) / 2.0f);
    dy = (float)(int)((544.0f - height * scale) / 2.0f);
    sGameX = dx;
    sGameY = dy;
    sGameW = width * scale;
    sGameH = height * scale;

    if (gPortConfig.displayStyle == PORT_STYLE_SHARP) {
        /* nearest-neighbour to 3x, then a smooth scale to the screen */
        vita2d_start_drawing_advanced(sSharp, SCE_GXM_SCENE_FRAGMENT_SET_DEPENDENCY);
        vita2d_texture_set_filters(sTex, SCE_GXM_TEXTURE_FILTER_POINT, SCE_GXM_TEXTURE_FILTER_POINT);
        vita2d_draw_texture_part_scale(sTex, 0, 0, 0, 0, (float)width, (float)height, (float)SHARP_K, (float)SHARP_K);
        vita2d_end_drawing();
        vita2d_start_drawing_advanced(NULL, SCE_GXM_SCENE_VERTEX_WAIT_FOR_DEPENDENCY);
        vita2d_clear_screen();
        DrawFrame(dx, dy, width * scale, height * scale);
        vita2d_texture_set_filters(sSharp, SCE_GXM_TEXTURE_FILTER_LINEAR, SCE_GXM_TEXTURE_FILTER_LINEAR);
        vita2d_draw_texture_part_scale(sSharp, dx, dy, 0, 0, (float)(width * SHARP_K), (float)(height * SHARP_K),
                                       scale / SHARP_K, scale / SHARP_K);
    } else {
        SceGxmTextureFilter f = gPortConfig.displayStyle == PORT_STYLE_SMOOTH ? SCE_GXM_TEXTURE_FILTER_LINEAR
                                                                               : SCE_GXM_TEXTURE_FILTER_POINT;
        vita2d_start_drawing();
        vita2d_clear_screen();
        DrawFrame(dx, dy, width * scale, height * scale);
        vita2d_texture_set_filters(sTex, f, f);
        vita2d_draw_texture_part_scale(sTex, dx, dy, 0, 0, (float)width, (float)height, scale, scale);
    }
    DrawPanels();
}

static int sMenuHintFrames; /* first start: how to open the port menu */

static void DrawToast(void)
{
    const char *msg = Port_CurrentMessage();
    if (!msg && sMenuHintFrames > 0) {
        sMenuHintFrames--;
        msg = "START + SELECT: Port-Men\xc3\xbc (Einstellungen, Schnellspeichern, Cheats)";
    }
    if (!msg)
        return;
    vita2d_draw_rectangle(0, 500, 960, 44, RGBA8(0, 0, 0, 170));
    vita2d_pgf_draw_text(sFont, 20, 530, RGBA8(255, 255, 255, 255), 1.0f, msg);
}

void Platform_Present(const uint32_t *pixels, int width, int height, int pitch, int zoomHeight)
{
    uint8_t *dst;
    unsigned stride;
    int y;

    sWdWhere = "Platform_Present (vita2d)";
    PerfFrame(sceKernelGetProcessTimeWide());
    vita2d_wait_rendering_done();
    dst = (uint8_t *)vita2d_texture_get_datap(sTex);
    stride = vita2d_texture_get_stride(sTex);
    for (y = 0; y < height; y++)
        memcpy(dst + y * stride, pixels + y * pitch, (size_t)width * 4);
    sLastW = width;
    sLastH = height;
    sLastZoom = zoomHeight;

    vita2d_pool_reset();
    DrawGame();
    DrawToast();
    DrawPerfCorner();
    SaveReport();
    vita2d_end_drawing();
    WaitDue();
    vita2d_swap_buffers();
    sLastPresentEnd = sceKernelGetProcessTimeWide();
    sWdWhere = "game logic (after present)";
}

static void ShowMessage(const char *title, const char *text)
{
    for (;;) {
        SceCtrlData pad;
        vita2d_start_drawing();
        vita2d_clear_screen();
        vita2d_pgf_draw_text(sFont, 40, 80, RGBA8(255, 120, 60, 255), 1.4f, title);
        vita2d_pgf_draw_text(sFont, 40, 140, RGBA8(230, 230, 230, 255), 1.0f, text);
        vita2d_pgf_draw_text(sFont, 40, 500, RGBA8(150, 150, 150, 255), 0.9f, "START: beenden / quit");
        vita2d_end_drawing();
        vita2d_swap_buffers();
        sceCtrlPeekBufferPositive(0, &pad, 1);
        if (pad.buttons & SCE_CTRL_START)
            break;
    }
}

static void ShowProgress(const char *text)
{
    vita2d_start_drawing();
    vita2d_clear_screen();
    vita2d_pgf_draw_text(sFont, 40, 80, RGBA8(255, 200, 80, 255), 1.4f, "Mystery Dungeon Vita " PMD_PORT_VERSION);
    vita2d_pgf_draw_text(sFont, 40, 140, RGBA8(230, 230, 230, 255), 1.0f, text);
    vita2d_end_drawing();
    vita2d_swap_buffers();
}

/* -------------------------------------------------------------- audio */

#define AUDIO_GRAIN 256
#define RING_FRAMES 8192 /* stereo frames, power of two */

static int16_t sRing[RING_FRAMES * 2];
static volatile uint32_t sRingWrite, sRingRead;
static int sAudioPort = -1;
static int16_t sHoldL, sHoldR;

void Platform_SubmitAudio(const int16_t *samples, int frames)
{
    int i;
    uint32_t w = sRingWrite;
    if (Port_TurboActive())
        return; /* fast forward: no sound */
    for (i = 0; i < frames; i++) {
        if (w - sRingRead >= RING_FRAMES - 1)
            break; /* full: drop the rest */
        sRing[(w & (RING_FRAMES - 1)) * 2] = samples[i * 2];
        sRing[(w & (RING_FRAMES - 1)) * 2 + 1] = samples[i * 2 + 1];
        w++;
    }
    sRingWrite = w;
}

static int AudioThread(SceSize args, void *argp)
{
    static int16_t buf[AUDIO_GRAIN * 2];
    (void)args; (void)argp;
    for (;;) {
        uint32_t r = sRingRead;
        int i;
        for (i = 0; i < AUDIO_GRAIN; i++) {
            if (r == sRingWrite) {
                /* underrun: hold the last sample (no click) */
                buf[i * 2] = i ? buf[i * 2 - 2] : sHoldL;
                buf[i * 2 + 1] = i ? buf[i * 2 - 1] : sHoldR;
            } else {
                buf[i * 2] = sRing[(r & (RING_FRAMES - 1)) * 2];
                buf[i * 2 + 1] = sRing[(r & (RING_FRAMES - 1)) * 2 + 1];
                r++;
            }
        }
        sRingRead = r;
        sHoldL = buf[AUDIO_GRAIN * 2 - 2];
        sHoldR = buf[AUDIO_GRAIN * 2 - 1];
        sceAudioOutOutput(sAudioPort, buf);
    }
    return 0;
}

static void AudioInit(void)
{
    SceUID th;
    sAudioPort = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, AUDIO_GRAIN, PORT_AUDIO_RATE,
                                     SCE_AUDIO_OUT_MODE_STEREO);
    if (sAudioPort < 0) {
        Platform_Log("audio: open port failed 0x%08x\n", sAudioPort);
        return;
    }
    {
        int vol[2] = {SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB};
        sceAudioOutSetVolume(sAudioPort, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vol);
    }
    th = sceKernelCreateThread("pmd_audio", AudioThread, 0x10000100, 0x10000, 0, 0, NULL);
    if (th >= 0)
        sceKernelStartThread(th, 0, NULL);
}

/* -------------------------------------------------------------- input */

/* ---- menu (START + SELECT) ---- */

static int Wrap(int v, int d, int n);

static const char *const sLangNames[PORT_LANG_COUNT] = {"Englisch", "Deutsch", "Französisch", "Italienisch", "Spanisch"};

/* First start with a European ROM: the language is asked once; later it is
 * changed in the port menu only, so that it never gets in the way. */
static void ChooseLanguage(void)
{
    static const char *const names[PORT_LANG_COUNT] = {"English", "Deutsch", "Fran\xc3\xa7" "ais", "Italiano", "Espa\xc3\xb1ol"};
    int sel = PORT_LANG_DE;
    unsigned prev = ~0u;
    Platform_Log("[ui] language chooser\n");
    for (;;) {
        SceCtrlData pad;
        unsigned pressed;
        int i, done = 0;
        sceCtrlPeekBufferPositive(0, &pad, 1);
        pressed = pad.buttons & ~prev;
        prev = pad.buttons;
        if (pressed & SCE_CTRL_UP) sel = Wrap(sel, -1, PORT_LANG_COUNT);
        if (pressed & SCE_CTRL_DOWN) sel = Wrap(sel, 1, PORT_LANG_COUNT);
        if (pressed & (SCE_CTRL_CROSS | SCE_CTRL_START)) done = 1;
        vita2d_pool_reset();
        vita2d_start_drawing();
        vita2d_clear_screen();
        vita2d_pgf_draw_text(sFont, 60, 60, RGBA8(255, 200, 80, 255), 1.3f,
                             "Pok\xc3\xa9mon Mystery Dungeon - Vita-Port " PMD_PORT_VERSION);
        vita2d_pgf_draw_text(sFont, 80, 130, RGBA8(220, 220, 220, 255), 1.0f, "Sprache / Language / Langue / Lingua / Idioma");
        for (i = 0; i < PORT_LANG_COUNT; i++)
            vita2d_pgf_draw_text(sFont, 100, 190 + i * 40, i == sel ? RGBA8(255, 230, 80, 255) : RGBA8(200, 200, 200, 255), 1.1f, names[i]);
        vita2d_pgf_draw_text(sFont, 80, 190 + sel * 40, RGBA8(255, 230, 80, 255), 1.1f, ">");
        vita2d_pgf_draw_text(sFont, 60, 500, RGBA8(150, 150, 150, 255), 0.85f,
                             "Später im Port-Menü (START + SELECT) änderbar  /  can be changed in the port menu later");
        vita2d_end_drawing();
        vita2d_wait_rendering_done();
        vita2d_swap_buffers();
        sceDisplayWaitVblankStart();
        if (done)
            break;
    }
    gPortConfig.language = sel;
    Port_ConfigSave();
    Platform_Log("[ui] language chosen: %d\n", sel);
}

/* The port menu: sections with a heading, scrolled when longer than the
 * screen, a line below that says what the selected item does. The view is
 * always the Full View (424x240); only the display style can be chosen.
 * 0.1.30: settings that only make sense together are one item each. */
enum {
    MI_H_DISPLAY, MI_STYLE, MI_FRAME, MI_PANELS, MI_FPS, MI_PERF, MI_LANG,
    MI_H_CONTROLS, MI_SQUARE, MI_TRIANGLE, MI_RSTICK, MI_TURBO,
    MI_H_COMFORT, MI_TEXT, MI_DSPEED, MI_WALK, MI_HPBARS, MI_MAPOVL, MI_STORAGE,
    MI_H_SAVE, MI_SLOT, MI_AUTOSAVE, MI_QSAVE, MI_QLOAD,
    MI_H_CHEATS, MI_CH_EXP, MI_CH_REWARD, MI_CH_RECRUIT, MI_CH_STATS, MI_CH_HUNGER, MI_CH_MAP, MI_CH_PP, MI_CH_SHOP,
    MI_BACK, MI_COUNT
};
#define MENU_ROWS 13 /* items drawn at once */

/* What Square and Triangle press (port menu; 0 and 1 are the old
 * settings: B, and L+R / L+A). */
static const char *const sSquareNames[6] = {"B", "Item werfen (L+R)", "L", "R", "Attacke einsetzen (L+A)", "Select"};
static const char *const sTriangleNames[6] = {"B", "Attacke einsetzen (L+A)", "L", "R", "Item werfen (L+R)", "Select"};
static const uint16_t sSquareKeys[6] = {KEY_B, KEY_L | KEY_R, KEY_L, KEY_R, KEY_L | KEY_A, KEY_SELECT};
static const uint16_t sTriangleKeys[6] = {KEY_B, KEY_L | KEY_A, KEY_L, KEY_R, KEY_L | KEY_R, KEY_SELECT};

static int IsHeading(int item)
{
    return item == MI_H_DISPLAY || item == MI_H_CONTROLS || item == MI_H_COMFORT || item == MI_H_SAVE || item == MI_H_CHEATS;
}

static const char *OnOff(int v)
{
    return v ? "an" : "aus";
}

/* Combined settings: each item writes several settings.ini keys. */
static int TextLevel(void)
{
    return gPortConfig.textInstant ? 2 : gPortConfig.msgFast ? 1 : 0;
}

static void SetTextLevel(int v)
{
    gPortConfig.textInstant = v >= 2;
    gPortConfig.msgFast = v >= 1;
}

static int HungerLevel(void)
{
    return gPortConfig.noHunger ? 2 : gPortConfig.bellySlow ? 1 : 0;
}

static void SetHungerLevel(int v)
{
    gPortConfig.noHunger = v == 2;
    gPortConfig.bellySlow = v == 1;
}

static int MapLevel(void)
{
    return gPortConfig.floorReveal ? 3 : gPortConfig.trapsVisible ? 2 : gPortConfig.stairsMarker ? 1 : 0;
}

static void SetMapLevel(int v)
{
    gPortConfig.stairsMarker = v >= 1;
    gPortConfig.trapsVisible = v >= 2;
    gPortConfig.floorReveal = v >= 3;
}

static int AutosaveLevel(void)
{
    return (gPortConfig.floorAutosave ? 1 : 0) | (gPortConfig.baseAutosave ? 2 : 0);
}

static void SetAutosaveLevel(int v)
{
    gPortConfig.floorAutosave = (v & 1) != 0;
    gPortConfig.baseAutosave = (v & 2) != 0;
}

static void SetStats(int v)
{
    gPortConfig.statAtk = gPortConfig.statDef = gPortConfig.statSpAtk = gPortConfig.statSpDef = gPortConfig.statSpeed = v;
}

static void SetReward(int v)
{
    gPortConfig.moneyMult = gPortConfig.iqMult = gPortConfig.rankMult = v;
}

static void MenuLine(int item, char *buf, size_t size)
{
    static const char *styles[] = {"Weich", "Scharf", "Pixelgenau"};
    static const char *frames[] = {"aus", "Artwork", "Bezel"};
    static const char *speeds[] = {"normal", "×1,5", "×2"};
    static const char *texts[] = {"normal", "schnell", "sofort"};
    static const char *recruit[] = {"normal", "+20 %", "+50 %"};
    static const char *hunger[] = {"normal", "halb so schnell", "aus"};
    static const char *maps[] = {"aus", "Treppe", "Treppe und Fallen", "ganze Ebene"};
    static const char *autos[] = {"aus", "jede neue Ebene", "Basis", "Ebene und Basis"};
    switch (item) {
        case MI_H_DISPLAY: snprintf(buf, size, "Bild"); break;
        case MI_STYLE: snprintf(buf, size, "Bilddarstellung: %s", styles[gPortConfig.displayStyle]); break;
        case MI_FRAME: snprintf(buf, size, "Rahmen: %s", frames[gPortConfig.frame]); break;
        case MI_PANELS: snprintf(buf, size, "Anzeigen im Rahmen: %s", OnOff(gPortConfig.sidePanels)); break;
        case MI_FPS: snprintf(buf, size, "Bildrate: %s", gPortConfig.frameRate30 ? "30" : "60"); break;
        case MI_PERF: snprintf(buf, size, "Eckanzeige FPS / CPU / Akku: %s", OnOff(gPortConfig.perfCorner)); break;
        case MI_LANG:
            if (Port_TextMultilingual())
                snprintf(buf, size, "Sprache: %s", sLangNames[gPortConfig.language < 0 ? 0 : gPortConfig.language]);
            else
                snprintf(buf, size, "Sprache: Englisch");
            break;
        case MI_H_CONTROLS: snprintf(buf, size, "Steuerung"); break;
        case MI_SQUARE: snprintf(buf, size, "Viereck: %s", sSquareNames[(unsigned)gPortConfig.squareThrow < 6 ? gPortConfig.squareThrow : 1]); break;
        case MI_TRIANGLE: snprintf(buf, size, "Dreieck: %s", sTriangleNames[(unsigned)gPortConfig.triangleMove < 6 ? gPortConfig.triangleMove : 1]); break;
        case MI_RSTICK: snprintf(buf, size, "Rechter Stick = diagonal gehen: %s", OnOff(gPortConfig.rightStickDiag)); break;
        case MI_TURBO: snprintf(buf, size, "Touchscreen halten = Schnellvorlauf: %s", OnOff(gPortConfig.turbo)); break;
        case MI_H_COMFORT: snprintf(buf, size, "Komfort"); break;
        case MI_TEXT: snprintf(buf, size, "Text: %s", texts[TextLevel()]); break;
        case MI_DSPEED: snprintf(buf, size, "Dungeon-Tempo: %s", speeds[gPortConfig.dungeonSpeed]); break;
        case MI_WALK: snprintf(buf, size, "Schneller laufen in Basis und Stadt: %s", OnOff(gPortConfig.walkFast)); break;
        case MI_HPBARS: snprintf(buf, size, "KP-Anzeigen (Gegner, Partner): %s", OnOff(gPortConfig.hpBars)); break;
        case MI_MAPOVL: snprintf(buf, size, "Karte immer sichtbar: %s", OnOff(gPortConfig.mapOverlay)); break;
        case MI_STORAGE: snprintf(buf, size, "Kangama-Lager ..."); break;
        case MI_H_SAVE: snprintf(buf, size, "Schnellspeicher"); break;
        case MI_SLOT: snprintf(buf, size, "Platz: %d", gPortConfig.saveSlot); break;
        case MI_AUTOSAVE: snprintf(buf, size, "Automatisch speichern: %s", autos[AutosaveLevel()]); break;
        case MI_QSAVE: snprintf(buf, size, "Schnellspeichern"); break;
        case MI_QLOAD: snprintf(buf, size, "Schnellladen"); break;
        case MI_H_CHEATS: snprintf(buf, size, "Sanfte Cheats"); break;
        case MI_CH_EXP: snprintf(buf, size, "Erfahrung ×%d", gPortConfig.expMultiplier); break;
        case MI_CH_REWARD: snprintf(buf, size, "Belohnungen ×%d", gPortConfig.moneyMult); break;
        case MI_CH_RECRUIT: snprintf(buf, size, "Rekrutierung: %s", recruit[gPortConfig.recruitBoost]); break;
        case MI_CH_STATS:
            if (gPortConfig.statAtk == 0)
                snprintf(buf, size, "Team-Werte: normal");
            else
                snprintf(buf, size, "Team-Werte: %+d0 %%", gPortConfig.statAtk);
            break;
        case MI_CH_HUNGER: snprintf(buf, size, "Hunger: %s", hunger[HungerLevel()]); break;
        case MI_CH_MAP: snprintf(buf, size, "Ebene aufdecken: %s", maps[MapLevel()]); break;
        case MI_CH_PP: snprintf(buf, size, "AP sparen: %s", OnOff(gPortConfig.ppSaver)); break;
        case MI_CH_SHOP: snprintf(buf, size, "Ladenpreise günstiger: %s", OnOff(gPortConfig.shopBuyHalf)); break;
        default: snprintf(buf, size, "Zurück zum Spiel"); break;
    }
}

/* One line on what the selected item does and when it works. */
static const char *MenuHelp(int item)
{
    switch (item) {
        case MI_STYLE: return "Weich und Scharf füllen den Bildschirm, Pixelgenau zeigt scharfe Pixel mit Rand.";
        case MI_FRAME: return "Was den Rand füllt - nur bei \"Pixelgenau\" sichtbar.";
        case MI_PANELS: return "Uhr, Magen, Wetter, Ebenen, Jobs, Items im Rand (nur Pixelgenau). Links tippen: Jobs.";
        case MI_FPS: return "30 spart Akku, das Spieltempo bleibt gleich.";
        case MI_PERF: return "Kleine Anzeige oben links.";
        case MI_LANG: return Port_TextMultilingual() ? "Sprache der Spieltexte." : "Diese ROM enthält nur Englisch.";
        case MI_SQUARE: case MI_TRIANGLE: return "Was die Taste drückt.";
        case MI_RSTICK: return "Der rechte Stick drückt R + Richtung (nur diagonale Schritte).";
        case MI_TURBO: return "Solange der Touchscreen berührt wird, läuft das Spiel schneller.";
        case MI_TEXT: return "schnell: Dungeon-Meldungen zügiger. sofort: dazu Textboxen sofort komplett.";
        case MI_DSPEED: return "Bewegungen und Gegnerzüge im Dungeon; Menüs und Texte bleiben normal.";
        case MI_WALK: return "Gehen ist Rennen.";
        case MI_HPBARS: return "Balken unter Gegnern, KP der Partner neben der Statuszeile.";
        case MI_MAPOVL: return "Die Karte bleibt halbtransparent über dem Dungeon, auch bei Meldungen.";
        case MI_STORAGE: return "Items zwischen Beutel und Lager tauschen - auch im Dungeon.";
        case MI_SLOT: return "Schnellspeichern und -laden benutzen diesen Platz.";
        case MI_AUTOSAVE: return "Schnellspeichert dabei in den gewählten Platz.";
        case MI_QSAVE: case MI_QLOAD: return "Geht nur, wenn die Spielfigur steuerbar ist.";
        case MI_CH_EXP: return "Erfahrungspunkte im Dungeon.";
        case MI_CH_REWARD: return "Geld, IQ und Rettungspunkte.";
        case MI_CH_RECRUIT: return "Chance, dass sich ein besiegtes Pokémon anschließt.";
        case MI_CH_STATS: return "Angriff, Abwehr und Initiative des Teams in 10-%-Schritten.";
        case MI_CH_HUNGER: return "Wie schnell der Magen leer wird.";
        case MI_CH_MAP: return "Was beim Betreten einer Ebene schon auf der Karte steht.";
        case MI_CH_PP: return "Jeder zweite Einsatz einer Attacke kostet keine AP.";
        case MI_CH_SHOP: return "Kaufen zum halben, Verkaufen zum doppelten Preis - im Dungeon ab der nächsten Ebene.";
    }
    return "";
}

static int Wrap(int v, int d, int n)
{
    return (v + d + n) % n;
}

static int Clamp(int v, int d, int lo, int hi)
{
    v += d;
    return v < lo ? lo : v > hi ? hi : v;
}

/* Changes an item; returns 1 when the menu should close. */
static int MenuChange(int item, int d)
{
    int step = d == 0 ? 1 : d; /* X on a value: next */
    switch (item) {
        case MI_LANG:
            if (Port_TextMultilingual())
                gPortConfig.language = Wrap(gPortConfig.language < 0 ? 0 : gPortConfig.language, step, PORT_LANG_COUNT);
            break;
        case MI_STYLE: gPortConfig.displayStyle = Wrap(gPortConfig.displayStyle, step, 3); break;
        case MI_FRAME: gPortConfig.frame = Wrap(gPortConfig.frame, step, 3); break;
        case MI_PANELS: gPortConfig.sidePanels ^= 1; break;
        case MI_FPS: gPortConfig.frameRate30 ^= 1; break;
        case MI_PERF: gPortConfig.perfCorner ^= 1; break;
        case MI_SQUARE: gPortConfig.squareThrow = Wrap(gPortConfig.squareThrow, step, 6); break;
        case MI_TRIANGLE: gPortConfig.triangleMove = Wrap(gPortConfig.triangleMove, step, 6); break;
        case MI_RSTICK: gPortConfig.rightStickDiag ^= 1; break;
        case MI_TURBO: gPortConfig.turbo ^= 1; break;
        case MI_TEXT: SetTextLevel(Wrap(TextLevel(), step, 3)); break;
        case MI_DSPEED: gPortConfig.dungeonSpeed = Wrap(gPortConfig.dungeonSpeed, step, 3); break;
        case MI_WALK: gPortConfig.walkFast ^= 1; break;
        case MI_HPBARS: gPortConfig.hpBars = gPortConfig.hpBars ? 0 : 2; break;
        case MI_MAPOVL: gPortConfig.mapOverlay ^= 1; break;
        case MI_SLOT: gPortConfig.saveSlot = 1 + Wrap(gPortConfig.saveSlot - 1, step, 3); break;
        case MI_AUTOSAVE: SetAutosaveLevel(Wrap(AutosaveLevel(), step, 4)); break;
        case MI_CH_EXP: gPortConfig.expMultiplier = 1 + Wrap(gPortConfig.expMultiplier - 1, step, 4); break;
        case MI_CH_REWARD: SetReward(1 + Wrap(gPortConfig.moneyMult - 1, step, 4)); break;
        case MI_CH_RECRUIT: gPortConfig.recruitBoost = Wrap(gPortConfig.recruitBoost, step, 3); break;
        case MI_CH_STATS: SetStats(Clamp(gPortConfig.statAtk, step, -3, 3)); break;
        case MI_CH_HUNGER: SetHungerLevel(Wrap(HungerLevel(), step, 3)); break;
        case MI_CH_MAP: SetMapLevel(Wrap(MapLevel(), step, 4)); break;
        case MI_CH_PP: gPortConfig.ppSaver ^= 1; break;
        case MI_CH_SHOP: gPortConfig.shopBuyHalf = gPortConfig.shopSellDouble = !gPortConfig.shopBuyHalf; break;
        case MI_QSAVE:
            if (d == 0) { Port_RequestQuickSave(); return 1; }
            break;
        case MI_QLOAD:
            if (d == 0) { Port_RequestQuickLoad(); return 1; }
            break;
        case MI_BACK:
            if (d == 0) return 1;
            break;
    }
    return 0;
}

static int NextItem(int sel, int d)
{
    do {
        sel = Wrap(sel, d, MI_COUNT);
    } while (IsHeading(sel));
    return sel;
}

static void RunStorage(void);

static void RunMenu(void)
{
    static int sel = MI_STYLE, top;
    unsigned prev = ~0u;
    char line[160];

    Platform_Log("[ui] menu open\n");
    sWdPause = 1;
    for (;;) {
        SceCtrlData pad;
        unsigned pressed;
        int i, close = 0;

        sceCtrlPeekBufferPositive(0, &pad, 1);
        pressed = pad.buttons & ~prev;
        prev = pad.buttons;
        if (pressed & SCE_CTRL_UP) sel = NextItem(sel, -1);
        if (pressed & SCE_CTRL_DOWN) sel = NextItem(sel, 1);
        if (pressed & SCE_CTRL_LEFT) close = MenuChange(sel, -1);
        if (pressed & SCE_CTRL_RIGHT) close = MenuChange(sel, 1);
        if ((pressed & SCE_CTRL_CROSS) && sel == MI_STORAGE) {
            /* a page of its own; back in the menu, the buttons it was left
             * with count as held until released */
            RunStorage();
            prev = ~0u;
            continue;
        }
        if (pressed & SCE_CTRL_CROSS) close = MenuChange(sel, 0) || close;
        if (pressed & (SCE_CTRL_CIRCLE | SCE_CTRL_START))
            close = 1;
        /* keep the selection (and its heading) on screen */
        if (sel < top + 1)
            top = sel > 0 && IsHeading(sel - 1) ? sel - 1 : sel;
        if (sel >= top + MENU_ROWS)
            top = sel - MENU_ROWS + 1;
        if (top > MI_COUNT - MENU_ROWS)
            top = MI_COUNT - MENU_ROWS;
        if (top < 0)
            top = 0;

        vita2d_pool_reset();
        DrawGame();
        vita2d_draw_rectangle(0, 0, 960, 544, RGBA8(0, 0, 0, 190));
        vita2d_pgf_draw_text(sFont, 60, 50, RGBA8(255, 200, 80, 255), 1.3f, "Port-Menü");
        vita2d_pgf_draw_text(sFont, 900 - vita2d_pgf_text_width(sFont, 0.8f, "Vita-Port " PMD_PORT_VERSION), 50,
                             RGBA8(150, 150, 150, 255), 0.8f, "Vita-Port " PMD_PORT_VERSION);
        for (i = 0; i < MENU_ROWS && top + i < MI_COUNT; i++) {
            int item = top + i;
            MenuLine(item, line, sizeof(line));
            vita2d_pgf_draw_text(sFont, IsHeading(item) ? 60 : 84, 92 + i * 31,
                                 item == sel ? RGBA8(255, 230, 80, 255) : IsHeading(item) ? RGBA8(140, 190, 255, 255) : RGBA8(220, 220, 220, 255),
                                 1.0f, line);
            if (item == sel)
                vita2d_pgf_draw_text(sFont, 60, 92 + i * 31, RGBA8(255, 230, 80, 255), 1.0f, ">");
        }
        if (top > 0)
            vita2d_pgf_draw_text(sFont, 900, 92, RGBA8(150, 150, 150, 255), 1.0f, "^");
        if (top + MENU_ROWS < MI_COUNT)
            vita2d_pgf_draw_text(sFont, 900, 92 + (MENU_ROWS - 1) * 31, RGBA8(150, 150, 150, 255), 1.0f, "v");
        vita2d_draw_rectangle(60, 478, 840, 1, RGBA8(90, 90, 90, 255));
        vita2d_pgf_draw_text(sFont, 60, 502, RGBA8(220, 220, 220, 255), 0.85f, MenuHelp(sel));
        vita2d_pgf_draw_text(sFont, 60, 530, RGBA8(150, 150, 150, 255), 0.8f,
                             "Steuerkreuz: wählen / ändern    X: ausführen    O / START: zurück");
        vita2d_end_drawing();
        vita2d_wait_rendering_done();
        vita2d_swap_buffers();
        sceDisplayWaitVblankStart();
        if (close)
            break;
    }
    Port_ConfigSave();
    Platform_Log("[ui] menu closed: view=%d style=%d frame=%d fps30=%d square=%d triangle=%d rstick=%d turbo=%d exp=x%d hunger=%d\n",
                 gPortConfig.viewMode, gPortConfig.displayStyle, gPortConfig.frame, gPortConfig.frameRate30, gPortConfig.squareThrow,
                 gPortConfig.triangleMove, gPortConfig.rightStickDiag, gPortConfig.turbo,
                 gPortConfig.expMultiplier, gPortConfig.noHunger);
    LogSettings("after the port menu");
    sAnchored = 0; /* the menu stalled the game: re-anchor the pacing */
    sWdPause = 0;
}


/* ---- job overview (short tap on the left margin) ---- */

static unsigned JobStatusColor(int status)
{
    switch (status) {
        case PORT_JOBST_OPEN: return PANEL_OPEN;
        case PORT_JOBST_ITEM: return PANEL_ITEM;
        case PORT_JOBST_DONE:
        case PORT_JOBST_REWARD: return PANEL_DONE;
        default: return PANEL_DIM;
    }
}

static int FrontTouched(void)
{
    SceTouchData t;
    return sceTouchPeek(SCE_TOUCH_PORT_FRONT, &t, 1) >= 1 && t.reportNum > 0;
}

/* The accepted jobs over the paused game: floor, dungeon, what to do, the
 * client, target and item, and how far the job is. Jobs in the dungeon
 * being explored come first. Closed by a tap or any button. */
static void RunJobOverview(void)
{
    const struct PortPanel *p;
    unsigned prev = ~0u;
    int touchPrev = 1; /* the opening tap may still be on the panel */
    char line[200];

    Port_PanelRefresh();
    p = Port_PanelGet();
    Platform_Log("[ui] job overview open (%d jobs)\n", p->jobCount);
    sWdPause = 1;
    for (;;) {
        SceCtrlData pad;
        unsigned pressed;
        int touch, close = 0, i, pass, y;

        sceCtrlPeekBufferPositive(0, &pad, 1);
        pressed = pad.buttons & ~prev;
        prev = pad.buttons;
        touch = FrontTouched();
        if (touch && !touchPrev)
            close = 1;
        touchPrev = touch;
        if (pressed & (SCE_CTRL_CROSS | SCE_CTRL_CIRCLE | SCE_CTRL_START | SCE_CTRL_TRIANGLE | SCE_CTRL_SQUARE | SCE_CTRL_SELECT))
            close = 1;

        vita2d_pool_reset();
        DrawGame();
        vita2d_draw_rectangle(0, 0, 960, 544, RGBA8(0, 0, 0, 205));
        if (p->inDungeon)
            snprintf(line, sizeof(line), "Jobs (%d/8)  -  jetzt: %s %s", p->jobCount, p->dungeonName, p->floorText);
        else
            snprintf(line, sizeof(line), "Jobs (%d/8)", p->jobCount);
        vita2d_pgf_draw_text(sFont, 40, 44, PANEL_HEAD, 1.2f, line);
        y = 92;
        if (p->jobCount == 0)
            vita2d_pgf_draw_text(sFont, 60, y, PANEL_TEXT, 1.0f, "Keine Jobs in der Jobliste.");
        /* pass 0: this dungeon, pass 1: the others */
        for (pass = 0; pass < 2; pass++) {
            for (i = 0; i < p->jobCount; i++) {
                const struct PortPanelJob *j = &p->jobs[i];
                unsigned col = JobStatusColor(j->status);
                int n;
                if ((pass == 0) != (j->here != 0))
                    continue;
                if (j->status == PORT_JOBST_OPEN)
                    vita2d_draw_fill_circle(52, y - 6, 6, col);
                else if (j->status == PORT_JOBST_SUSPENDED)
                    vita2d_draw_rectangle(46, y - 7, 12, 3, col);
                else
                    DrawCheck(45, y - 13, 14, col);
                vita2d_pgf_draw_text(sFont, 70, y, j->here ? PANEL_ITEM : PANEL_TEXT, j->floorText[0] ? 1.0f : 0.7f,
                                     j->floorText[0] ? j->floorText : "\xc3\xbc" "berall");
                snprintf(line, sizeof(line), "%s:  %s%s", j->dungeonName, j->what, j->special ? "  (Sonderauftrag)" : "");
                vita2d_pgf_draw_text(sFont, 140, y, j->here ? PANEL_TEXT : RGBA8(200, 200, 200, 255), 1.0f, line);
                n = snprintf(line, sizeof(line), "Kunde: %s", j->client[0] ? j->client : "-");
                if (j->target[0] && j->kind != PORT_JOB_RESCUE_CLIENT && j->kind != PORT_JOB_FIND_ITEM)
                    n += snprintf(line + n, sizeof(line) - n, "   Ziel: %s", j->target);
                if (j->item[0])
                    snprintf(line + n, sizeof(line) - n, "   Item: %s", j->item);
                vita2d_pgf_draw_text(sFont, 140, y + 22, PANEL_DIM, 0.8f, line);
                vita2d_pgf_draw_text(sFont, 640, y + 22, col, 0.8f, j->statusText);
                y += 52;
            }
        }
        vita2d_pgf_draw_text(sFont, 40, 528, PANEL_DIM, 0.8f, "Tippen oder Taste: zur\xc3\xbc" "ck zum Spiel");
        vita2d_end_drawing();
        vita2d_wait_rendering_done();
        vita2d_swap_buffers();
        sceDisplayWaitVblankStart();
        if (close)
            break;
    }
    Platform_Log("[ui] job overview closed\n");
    sAnchored = 0; /* the overview stalled the game: re-anchor the pacing */
    sWdPause = 0;
}

/* ---- Kangaskhan storage (port menu, "Kangama-Lager") ---- */

#define ST_ROWS 18
#define ST_ROW_H 21
#define ST_TOP 112

static const char *StorageTag(int refuse)
{
    switch (refuse) {
        case PORT_STORAGE_ERR_SHOP: return "Laden";
        case PORT_STORAGE_ERR_STICKY: return "klebrig";
        case PORT_STORAGE_ERR_MONEY: return "nicht lagerbar";
        case PORT_STORAGE_ERR_FULL: return "Lager voll";
        default: return "";
    }
}

/* One column: entries top..top+ST_ROWS, the selection marked. */
static void DrawStorageColumn(const struct PortStorageEntry *e, int count, int isBag, int sel, int top, int active,
                              float x, float w)
{
    char buf[24];
    int i;
    for (i = 0; i < ST_ROWS && top + i < count; i++) {
        const struct PortStorageEntry *it = &e[top + i];
        int y = ST_TOP + i * ST_ROW_H, tagW = 0;
        int ok = it->refuse == PORT_STORAGE_OK;
        unsigned col = ok ? PANEL_TEXT : PANEL_DIM;
        if (top + i == sel) {
            vita2d_draw_rectangle(x - 6, y - 16, w + 12, ST_ROW_H - 1, active ? RGBA8(90, 70, 20, 230) : RGBA8(50, 50, 60, 200));
            if (active)
                vita2d_pgf_draw_text(sFont, (int)x - 4, y, PANEL_HEAD, 0.85f, ">");
        }
        if (isBag && it->set)
            vita2d_pgf_draw_text(sFont, (int)x + 12, y, PANEL_ITEM, 0.6f, "L+R");
        vita2d_pgf_draw_text(sFont, (int)x + (isBag ? 46 : 12), y, col, 0.85f, it->name);
        if (!ok && isBag) {
            const char *tag = StorageTag(it->refuse);
            tagW = vita2d_pgf_text_width(sFont, 0.6f, tag);
            vita2d_pgf_draw_text(sFont, (int)(x + w - tagW), y, PANEL_OPEN, 0.6f, tag);
            tagW += 10;
        }
        if (!isBag || it->thrown) {
            int tw;
            snprintf(buf, sizeof(buf), isBag ? "x%d" : "%d", it->count);
            tw = vita2d_pgf_text_width(sFont, 0.85f, buf);
            vita2d_pgf_draw_text(sFont, (int)(x + w - tagW - tw), y, isBag ? PANEL_ITEM : col, 0.85f, buf);
        }
    }
    if (top > 0)
        vita2d_pgf_draw_text(sFont, (int)(x + w / 2), ST_TOP - 22, PANEL_DIM, 0.8f, "^");
    if (top + ST_ROWS < count)
        vita2d_pgf_draw_text(sFont, (int)(x + w / 2), ST_TOP + ST_ROWS * ST_ROW_H - 6, PANEL_DIM, 0.8f, "v");
}

static int ClampSel(int sel, int count)
{
    return sel >= count ? count - 1 : sel < 0 ? 0 : sel;
}

/* Bag (left) and Kangaskhan's storage (right) over the paused game; X or O
 * moves the selected item to the other side (port/port_storage.c: the
 * town's rules), Triangle/START closes. Works anywhere, as long as the game
 * waits for the player with no menu of its own open. */
static void RunStorage(void)
{
    static struct PortStorageView v;
    int col = 0, sel[2] = {0, 0}, top[2] = {0, 0}, held = 0, moves = 0;
    unsigned prev = ~0u, msgColor = PANEL_DIM;
    char msg[160] = "", line[160];

    Port_StorageList(&v);
    Platform_Log("[ui] storage open (bag %d, storage %d kinds, safe %d)\n", v.bagCount, v.storeCount, v.safe);
    if (v.valid && (v.noBag || !v.safe)) {
        snprintf(msg, sizeof(msg), "%s", Port_StorageReason(v.noBag ? PORT_STORAGE_ERR_NOBAG : PORT_STORAGE_ERR_STATE));
        msgColor = PANEL_OPEN;
    }
    sWdPause = 1;
    for (;;) {
        SceCtrlData pad;
        unsigned pressed, rep;
        int close = 0, i, count[2];

        sceCtrlPeekBufferPositive(0, &pad, 1);
        pressed = pad.buttons & ~prev;
        prev = pad.buttons;
        /* up/down repeat while held */
        rep = pad.buttons & (SCE_CTRL_UP | SCE_CTRL_DOWN);
        if (rep && !(pressed & rep)) {
            if (++held > 20 && held % 4 == 0)
                pressed |= rep;
        } else {
            held = 0;
        }
        count[0] = v.bagCount;
        count[1] = v.storeCount;
        if (pressed & (SCE_CTRL_TRIANGLE | SCE_CTRL_START | SCE_CTRL_SELECT))
            close = 1;
        if (pressed & SCE_CTRL_LEFT) col = 0;
        if (pressed & SCE_CTRL_RIGHT) col = 1;
        if (count[col] > 0) {
            if (pressed & SCE_CTRL_UP) sel[col] = (sel[col] + count[col] - 1) % count[col];
            if (pressed & SCE_CTRL_DOWN) sel[col] = (sel[col] + 1) % count[col];
            if (pressed & SCE_CTRL_LTRIGGER) sel[col] = ClampSel(sel[col] - ST_ROWS, count[col]);
            if (pressed & SCE_CTRL_RTRIGGER) sel[col] = ClampSel(sel[col] + ST_ROWS, count[col]);
        }
        if ((pressed & (SCE_CTRL_CROSS | SCE_CTRL_CIRCLE)) && count[col] > 0) {
            int r = col == 0 ? Port_StorageDeposit(v.bag[sel[col]].slot, msg, sizeof(msg))
                             : Port_StorageWithdraw(v.store[sel[col]].id, msg, sizeof(msg));
            msgColor = r == PORT_STORAGE_OK ? PANEL_DONE : PANEL_OPEN;
            if (r == PORT_STORAGE_OK)
                moves++;
            Port_StorageList(&v);
            count[0] = v.bagCount;
            count[1] = v.storeCount;
        }
        for (i = 0; i < 2; i++) {
            sel[i] = ClampSel(sel[i], count[i]);
            if (sel[i] < top[i])
                top[i] = sel[i];
            if (sel[i] >= top[i] + ST_ROWS)
                top[i] = sel[i] - ST_ROWS + 1;
            if (top[i] < 0)
                top[i] = 0;
        }

        vita2d_pool_reset();
        DrawGame();
        vita2d_draw_rectangle(0, 0, 960, 544, RGBA8(0, 0, 0, 215));
        vita2d_pgf_draw_text(sFont, 40, 44, PANEL_HEAD, 1.2f, "Kangama-Lager");
        if (!v.valid) {
            vita2d_pgf_draw_text(sFont, 60, 110, PANEL_TEXT, 1.0f, "Kein Spielstand geladen.");
        } else {
            snprintf(line, sizeof(line), "Beutel %d/%d", v.bagCount, PORT_STORAGE_BAG);
            vita2d_pgf_draw_text(sFont, 40, 84, col == 0 ? PANEL_HEAD : PANEL_TEXT, 0.95f, line);
            snprintf(line, sizeof(line), "Lager (%d %s)", v.storeCount, v.storeCount == 1 ? "Sorte" : "Sorten");
            vita2d_pgf_draw_text(sFont, 500, 84, col == 1 ? PANEL_HEAD : PANEL_TEXT, 0.95f, line);
            vita2d_draw_rectangle(40, 92, 420, 1, PANEL_DIM);
            vita2d_draw_rectangle(500, 92, 420, 1, PANEL_DIM);
            if (v.bagCount == 0)
                vita2d_pgf_draw_text(sFont, 52, ST_TOP, PANEL_DIM, 0.85f, "(leer)");
            if (v.storeCount == 0)
                vita2d_pgf_draw_text(sFont, 512, ST_TOP, PANEL_DIM, 0.85f, "(leer)");
            DrawStorageColumn(v.bag, v.bagCount, 1, sel[0], top[0], col == 0, 40, 420);
            DrawStorageColumn(v.store, v.storeCount, 0, sel[1], top[1], col == 1, 500, 420);
        }
        if (msg[0])
            vita2d_pgf_draw_text(sFont, 40, 502, msgColor, 0.85f, msg);
        vita2d_pgf_draw_text(sFont, 40, 528, PANEL_DIM, 0.8f,
                             "Steuerkreuz: w\xc3\xa4hlen, links/rechts: Beutel/Lager   X/O: umlagern   L/R: bl\xc3\xa4ttern   Dreieck/START: zur\xc3\xbc" "ck");
        vita2d_end_drawing();
        vita2d_wait_rendering_done();
        vita2d_swap_buffers();
        sceDisplayWaitVblankStart();
        if (close)
            break;
    }
    Platform_Log("[ui] storage closed (%d moved, bag %d)\n", moves, v.bagCount);
    sAnchored = 0; /* the page stalled the game: re-anchor the pacing */
    sWdPause = 0;
}

/* ---- input ---- */

static int sWaitRelease; /* after the menu: ignore buttons until released */
#define TAP_FRAMES 15  /* a touch released within this many frames is a tap */
#define TAP_ZONE_W 64  /* without panels: the tap zone at the screen's left edge */
static int sTouchFrames, sTouchLeft, sTouchX, sTouchY;
static int sTouchIgnore; /* the tap that closed the overview: ignored until released */
/* The rear touch panel is deliberately unused: it is too easy to touch by accident. */

/* crumbs.txt: the last actions of the game, rewritten six times a second (a
 * crash without a usable core dump still leaves this trace). The file
 * itself is written by a low-priority thread: open/write/rename on the
 * memory card take milliseconds and stalled the game loop (catch-up frames). */
static char sCrumbBuf[2048];
static volatile int sCrumbLen;  /* > 0: sCrumbBuf waits for the writer */
static SceUID sCrumbSema = -1;

static int CrumbThread(SceSize args, void *argp)
{
    (void)args; (void)argp;
    for (;;) {
        sceKernelWaitSema(sCrumbSema, 1, NULL);
        __sync_synchronize();
        if (sCrumbLen > 0)
            Platform_WriteFile("crumbs.txt", sCrumbBuf, (size_t)sCrumbLen);
        __sync_synchronize();
        sCrumbLen = 0;
    }
    return 0;
}

/* Watchdog: run8 froze in a dungeon without a crash (no frames, not even the
 * system overlay) and the host could not reproduce it. When the game thread
 * has not polled the input for 30 s outside the port menus (longer than
 * the first text index build, ~10 s), this thread
 * writes watchdog.txt (frame, last platform call, crumbs; with sceIo, as the
 * stuck thread may hold the stdio lock of the log) and then crashes on
 * purpose: the core dump (ux0:data/ *.psp2dmp) holds the registers and the
 * stack of every thread, so it shows where the game thread hangs. */
static int WatchdogThread(SceSize args, void *argp)
{
    unsigned last = sWdBeat, still = 0;
    (void)args; (void)argp;
    for (;;) {
        sceKernelDelayThread(500 * 1000);
        if (sWdPause || sWdBeat != last) {
            last = sWdBeat;
            still = 0;
            continue;
        }
        if (++still < 60)
            continue;
        {
            static char buf[2600];
            SceKernelThreadInfo ti;
            int n = snprintf(buf, sizeof(buf), "pmd %s watchdog: no game frame for 30 s, frame %u, in %s\n",
                             PMD_PORT_VERSION, (unsigned)Port_FrameCounter(), sWdWhere);
            n += snprintf(buf + n, sizeof(buf) - n, "pacing: vcount %d, anchor vcount %u frame %u, late %d, turbo %d\n",
                          sceDisplayGetVcount(), sAnchorVcount, sAnchorFrame, FrameLate(), Port_TurboActive());
            memset(&ti, 0, sizeof(ti));
            ti.size = sizeof(ti);
            if (sMainThread >= 0 && sceKernelGetThreadInfo(sMainThread, &ti) >= 0)
                n += snprintf(buf + n, sizeof(buf) - n, "game thread: status 0x%x, wait type 0x%x, wait id 0x%x, priority %d\n",
                              (unsigned)ti.status, (unsigned)ti.waitType, (unsigned)ti.waitId, (int)ti.currentPriority);
            n += Port_CrumbText(buf + n, (int)sizeof(buf) - n);
            Platform_WriteFile("watchdog.txt", buf, (size_t)n);
            sceKernelDelayThread(200 * 1000);
            *(volatile int *)0 = 0x57444f47; /* "WDOG": core dump with all threads */
        }
    }
    return 0;
}

static void WriteCrumbs(void)
{
    static unsigned sCount;
    static int sThreadState; /* 0 = not started, 1 = running, -1 = failed */
    static int sWdStarted;
    int n;
    sWdBeat++;
    if (!sWdStarted) {
        /* 16 KiB: snprintf + sceIo (8 KiB up to 0.1.22; run9/run10 left no watchdog.txt) */
        SceUID wd = sceKernelCreateThread("pmd_watchdog", WatchdogThread, 0x10000100 - 10, 0x4000, 0, 0, NULL);
        int ok = wd >= 0 ? sceKernelStartThread(wd, 0, NULL) : wd;
        sWdStarted = 1;
        Platform_Log("[thread] watchdog: 0x%08x / start 0x%08x\n", (unsigned)wd, (unsigned)ok);
    }
    if (++sCount % 10)
        return;
    if (sThreadState == 0) {
        SceUID th;
        sThreadState = -1;
        sCrumbSema = sceKernelCreateSema("pmd_crumbs", 0, 0, 1, NULL);
        if (sCrumbSema >= 0) {
            th = sceKernelCreateThread("pmd_crumbs", CrumbThread, 0x10000100 + 20, 0x4000, 0, 0, NULL);
            if (th >= 0 && sceKernelStartThread(th, 0, NULL) >= 0)
                sThreadState = 1;
            Platform_Log("[thread] crumbs writer: 0x%08x (%s)\n", (unsigned)th, sThreadState > 0 ? "running" : "failed");
        }
    }
    if (sThreadState > 0 && sCrumbLen != 0)
        return; /* the writer is still busy: next time */
    n = snprintf(sCrumbBuf, sizeof(sCrumbBuf), "pmd %s crumbs (newest last)\n", PMD_PORT_VERSION);
    n += Port_CrumbText(sCrumbBuf + n, (int)sizeof(sCrumbBuf) - n);
    if (sThreadState > 0) {
        __sync_synchronize();
        sCrumbLen = n;
        sceKernelSignalSema(sCrumbSema, 1);
    } else {
        Platform_WriteFile("crumbs.txt", sCrumbBuf, (size_t)n);
    }
}

uint16_t Platform_PollKeys(void)
{
    SceCtrlData pad;
    uint16_t keys = 0;

    sWdWhere = "game logic/rendering (after input)";
    WriteCrumbs();

    sceCtrlPeekBufferPositive(0, &pad, 1);
    if ((pad.buttons & (SCE_CTRL_START | SCE_CTRL_SELECT)) == (SCE_CTRL_START | SCE_CTRL_SELECT)) {
        RunMenu();
        sWaitRelease = 1;
        return 0;
    }
    if (sWaitRelease) {
        if (pad.buttons & (SCE_CTRL_START | SCE_CTRL_SELECT | SCE_CTRL_CROSS | SCE_CTRL_CIRCLE))
            return 0;
        sWaitRelease = 0;
    }

    if (pad.buttons & SCE_CTRL_CROSS) keys |= KEY_A;    /* confirm / attack */
    if (pad.buttons & SCE_CTRL_CIRCLE) keys |= KEY_B;   /* cancel / run */
    /* Square: throw the set item (the game's L+R), Triangle: use the set
     * move (L+A); each can be turned back into a plain B in the menu. */
    if (pad.buttons & SCE_CTRL_SQUARE)
        keys |= sSquareKeys[(unsigned)gPortConfig.squareThrow < 6 ? gPortConfig.squareThrow : 1];
    if (pad.buttons & SCE_CTRL_TRIANGLE)
        keys |= sTriangleKeys[(unsigned)gPortConfig.triangleMove < 6 ? gPortConfig.triangleMove : 1];
    if (pad.buttons & SCE_CTRL_LTRIGGER) keys |= KEY_L;
    if (pad.buttons & SCE_CTRL_RTRIGGER) keys |= KEY_R;
    if (pad.buttons & SCE_CTRL_START) keys |= KEY_START;
    if (pad.buttons & SCE_CTRL_SELECT) keys |= KEY_SELECT;
    if ((pad.buttons & SCE_CTRL_UP) || pad.ly < 128 - 64) keys |= KEY_UP;
    if ((pad.buttons & SCE_CTRL_DOWN) || pad.ly > 128 + 64) keys |= KEY_DOWN;
    if ((pad.buttons & SCE_CTRL_LEFT) || pad.lx < 128 - 64) keys |= KEY_LEFT;
    if ((pad.buttons & SCE_CTRL_RIGHT) || pad.lx > 128 + 64) keys |= KEY_RIGHT;
    /* Right stick: R + direction = diagonal moves / turning in place. */
    if (gPortConfig.rightStickDiag) {
        int dx = (int)pad.rx - 128, dy = (int)pad.ry - 128;
        if (dx * dx + dy * dy > 64 * 64) {
            keys |= KEY_R;
            if (dy < -40) keys |= KEY_UP;
            if (dy > 40) keys |= KEY_DOWN;
            if (dx < -40) keys |= KEY_LEFT;
            if (dx > 40) keys |= KEY_RIGHT;
        }
    }
    /* Front touch held: fast forward. A short tap that starts on the left
     * margin (the floor bar; the left edge when there are no panels) opens
     * the job overview instead: there fast forward starts only once the
     * touch is held longer than a tap. */
    {
        SceTouchData t;
        int touched = sceTouchPeek(SCE_TOUCH_PORT_FRONT, &t, 1) >= 1 && t.reportNum > 0;
        if (touched && sTouchIgnore) {
            /* still the touch that closed the overview */
        } else if (touched) {
            int x = t.report[0].x / 2, y = t.report[0].y / 2; /* panel: 1920x1088 */
            if (sTouchFrames == 0) {
                float zone = sGameX >= PANEL_MIN_W ? sGameX : TAP_ZONE_W;
                sTouchLeft = x < zone;
                sTouchX = x;
                sTouchY = y;
            } else if (abs(x - sTouchX) > 30 || abs(y - sTouchY) > 30) {
                sTouchLeft = 0; /* a swipe, not a tap */
            }
            if (sTouchFrames < 1000)
                sTouchFrames++;
            if (gPortConfig.turbo && (!sTouchLeft || sTouchFrames > TAP_FRAMES))
                keys |= PORT_KEY_TURBO;
        } else {
            int tap = sTouchFrames > 0 && sTouchFrames <= TAP_FRAMES && sTouchLeft;
            sTouchFrames = 0;
            sTouchIgnore = 0;
            if (tap) {
                RunJobOverview();
                sWaitRelease = 1;
                sTouchIgnore = 1;
                return 0;
            }
        }
    }
    return keys;
}

/* -------------------------------------------------------------- files */

int Platform_LoadFlash(void *data, size_t size)
{
    SceUID fd = sceIoOpen(SAVE_PATH, SCE_O_RDONLY, 0);
    int n;
    if (fd < 0)
        return 0;
    memset(data, 0xFF, size);
    n = sceIoRead(fd, data, size);
    sceIoClose(fd);
    return n > 0;
}

/* The save file is written by a thread: run12 had a 1.6 s frame at a save
 * (sceIoOpen/Write/Remove/Rename on ux0 can block). The game thread copies
 * the 128 KiB into sSavePend and goes on; the writer takes the newest copy.
 * The result is logged by the game thread (SaveReport, Platform_Present),
 * as Platform_Log is not thread-safe. Without the thread: written directly. */
#define SAVE_MAX (128 * 1024)
static uint8_t sSavePend[SAVE_MAX], sSaveWork[SAVE_MAX];
static size_t sSavePendSize;
static volatile int sSavePending;   /* sSavePend holds data not yet taken */
static volatile int sSaveBusy;      /* the writer is writing */
static volatile int sSaveDone, sSaveMs, sSaveErr; /* result for SaveReport */
static SceUID sSaveSema = -1, sSaveLock = -1;
static int sSaveThread; /* 0 = not started, 1 = running, -1 = failed */

static int SaveWrite(const void *data, size_t size)
{
    SceUID fd = sceIoOpen(SAVE_PATH ".tmp", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    int n;
    if (fd < 0)
        return fd;
    n = sceIoWrite(fd, data, size);
    sceIoClose(fd);
    if (n != (int)size)
        return n < 0 ? n : -1;
    sceIoRemove(SAVE_PATH);
    return sceIoRename(SAVE_PATH ".tmp", SAVE_PATH);
}

static int SaveThread(SceSize args, void *argp)
{
    (void)args; (void)argp;
    for (;;) {
        size_t size;
        SceUInt64 t0;
        int err;
        sceKernelWaitSema(sSaveSema, 1, NULL);
        sceKernelLockMutex(sSaveLock, 1, NULL);
        if (!sSavePending) {
            sceKernelUnlockMutex(sSaveLock, 1);
            continue;
        }
        size = sSavePendSize;
        memcpy(sSaveWork, sSavePend, size);
        sSavePending = 0;
        sSaveBusy = 1;
        sceKernelUnlockMutex(sSaveLock, 1);
        t0 = sceKernelGetProcessTimeWide();
        err = SaveWrite(sSaveWork, size);
        sSaveMs = (int)((sceKernelGetProcessTimeWide() - t0) / 1000);
        sSaveErr = err < 0 ? err : 0;
        __sync_synchronize();
        sSaveDone++;
        sSaveBusy = 0;
    }
    return 0;
}

static void SaveReport(void)
{
    static int sReported;
    if (sSaveDone == sReported)
        return;
    sReported = sSaveDone;
    if (sSaveErr)
        Platform_Log("[error] save: cannot write pmd_red.sav (0x%08x)\n", (unsigned)sSaveErr);
    else
        Platform_Log("[event] game saved (pmd_red.sav, written in %d ms by the save thread)\n", sSaveMs);
}

/* Before the app exits: wait up to 3 s for a pending save. */
static void SaveFlush(void)
{
    int i;
    for (i = 0; i < 300 && sSaveThread > 0 && (sSavePending || sSaveBusy); i++)
        sceKernelDelayThread(10 * 1000);
    SaveReport();
}

void Platform_SaveFlash(const void *data, size_t size)
{
    if (size > SAVE_MAX)
        size = SAVE_MAX;
    if (sSaveThread == 0) {
        SceUID th;
        sSaveThread = -1;
        sSaveSema = sceKernelCreateSema("pmd_save", 0, 0, 16, NULL);
        sSaveLock = sceKernelCreateMutex("pmd_save_lock", 0, 0, NULL);
        if (sSaveSema >= 0 && sSaveLock >= 0) {
            th = sceKernelCreateThread("pmd_save", SaveThread, 0x10000100 + 10, 0x4000, 0, 0, NULL);
            if (th >= 0 && sceKernelStartThread(th, 0, NULL) >= 0)
                sSaveThread = 1;
            Platform_Log("[thread] save writer: 0x%08x (%s)\n", (unsigned)th, sSaveThread > 0 ? "running" : "failed");
        }
    }
    if (sSaveThread > 0) {
        sceKernelLockMutex(sSaveLock, 1, NULL);
        memcpy(sSavePend, data, size);
        sSavePendSize = size;
        sSavePending = 1;
        sceKernelUnlockMutex(sSaveLock, 1);
        sceKernelSignalSema(sSaveSema, 1);
        return;
    }
    {
        SceUInt64 t0 = sceKernelGetProcessTimeWide();
        int err = SaveWrite(data, size);
        if (err < 0)
            Platform_Log("[error] save: cannot write pmd_red.sav (0x%08x)\n", (unsigned)err);
        else
            Platform_Log("[event] game saved (pmd_red.sav, %u ms)\n",
                         (unsigned)((sceKernelGetProcessTimeWide() - t0) / 1000));
    }
}

long Platform_ReadFile(const char *name, void *data, size_t size)
{
    char path[256];
    SceUID fd;
    int n;
    snprintf(path, sizeof(path), DATA_DIR "/%s", name);
    fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0)
        return -1;
    n = sceIoRead(fd, data, size);
    sceIoClose(fd);
    return n < 0 ? -1 : n;
}

int Platform_WriteFile(const char *name, const void *data, size_t size)
{
    char path[256], tmp[260];
    SceUID fd;
    int n;
    snprintf(path, sizeof(path), DATA_DIR "/%s", name);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    fd = sceIoOpen(tmp, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0)
        return -1;
    n = sceIoWrite(fd, data, size);
    sceIoClose(fd);
    if (n != (int)size) {
        sceIoRemove(tmp);
        return -1;
    }
    sceIoRemove(path);
    return sceIoRename(tmp, path) < 0 ? -1 : 0;
}

/* Finds the US ROM among the .gba files in ux0:data/pmd/. */
static unsigned char *LoadRom(size_t *outSize, int *foundAny)
{
    SceUID dir = sceIoDopen(DATA_DIR);
    SceIoDirent ent;
    unsigned char *rom = NULL;

    *foundAny = 0;
    if (dir < 0)
        return NULL;
    while (sceIoDread(dir, &ent) > 0) {
        size_t len = strlen(ent.d_name);
        char path[512];
        SceUID fd;
        if (len < 4 || strcasecmp(ent.d_name + len - 4, ".gba") != 0)
            continue;
        *foundAny = 1;
        snprintf(path, sizeof(path), DATA_DIR "/%s", ent.d_name);
        if (ent.d_stat.st_size != PORT_ROM_SIZE) {
            Platform_Log("rom: %s has the wrong size\n", ent.d_name);
            continue;
        }
        rom = (unsigned char *)malloc(PORT_ROM_SIZE);
        fd = sceIoOpen(path, SCE_O_RDONLY, 0);
        if (fd >= 0 && rom) {
            /* in 4 MiB pieces with a progress line (the memory card reads
             * ~10-30 MB/s: 32 MiB take seconds) */
            uint64_t t0 = sceKernelGetProcessTimeWide(), us;
            int n = 0, got;
            while (n < (int)PORT_ROM_SIZE) {
                char msg[96];
                snprintf(msg, sizeof(msg), "ROM wird gelesen ... / reading the ROM ... %d %%", n / (int)(PORT_ROM_SIZE / 100));
                ShowProgress(msg);
                got = sceIoRead(fd, rom + n, (PORT_ROM_SIZE - n) < (4u << 20) ? PORT_ROM_SIZE - n : (4u << 20));
                if (got <= 0)
                    break;
                n += got;
            }
            sceIoClose(fd);
            us = sceKernelGetProcessTimeWide() - t0;
            /* the game code only: the SHA-1 of the whole ROM took ~4 s here
             * (romindex.bin keeps it) */
            if (n == (int)PORT_ROM_SIZE && Port_RomVersion(rom, (size_t)n) != 0) {
                Platform_Log("rom: using %s (game code B24%c, %s)\n", ent.d_name, Port_RomVersion(rom, (size_t)n),
                             Port_RomVersion(rom, (size_t)n) == 'E' ? "USA, the version this port is made from"
                                                                     : "another version: data is matched by content");
                Platform_Log("[start] rom read: %u ms (%u KB/s)\n", (unsigned)(us / 1000),
                             (unsigned)((uint64_t)n * 1000000u / 1024u / (us ? us : 1)));
                *outSize = (size_t)n;
                break;
            }
            Platform_Log("rom: %s is not Pokemon Mystery Dungeon - Red Rescue Team\n", ent.d_name);
        }
        free(rom);
        rom = NULL;
    }
    sceIoDclose(dir);
    return rom;
}

/* --------------------------------------------------------------- main */

/* libgcc reaches pthreads only through *weak* references, which never pull
 * an object out of a static archive: on the Vita they all resolved to NULL,
 * so libgcc took the program for single-threaded and the emulated TLS behind
 * the renderer's __thread scanline buffers would be shared by all render
 * threads. Taking the address of every gthreads entry point forces them in
 * (same fix as in the Minish Cap and Zero Mission ports). */
void *const gPmdGthreadsLink[] = {
    (void *)&pthread_attr_destroy,   (void *)&pthread_attr_init,         (void *)&pthread_attr_setdetachstate,
    (void *)&pthread_cancel,         (void *)&pthread_cond_broadcast,    (void *)&pthread_cond_destroy,
    (void *)&pthread_cond_init,      (void *)&pthread_cond_signal,       (void *)&pthread_cond_timedwait,
    (void *)&pthread_cond_wait,      (void *)&pthread_create,            (void *)&pthread_detach,
    (void *)&pthread_equal,          (void *)&pthread_exit,              (void *)&pthread_getschedparam,
    (void *)&pthread_getspecific,    (void *)&pthread_join,              (void *)&pthread_key_create,
    (void *)&pthread_key_delete,     (void *)&pthread_mutex_destroy,     (void *)&pthread_mutex_init,
    (void *)&pthread_mutex_lock,     (void *)&pthread_mutex_timedlock,   (void *)&pthread_mutex_trylock,
    (void *)&pthread_mutex_unlock,   (void *)&pthread_mutexattr_destroy, (void *)&pthread_mutexattr_init,
    (void *)&pthread_mutexattr_settype, (void *)&pthread_once,           (void *)&pthread_rwlock_rdlock,
    (void *)&pthread_rwlock_tryrdlock, (void *)&pthread_rwlock_trywrlock, (void *)&pthread_rwlock_unlock,
    (void *)&pthread_rwlock_wrlock,  (void *)&pthread_self,              (void *)&pthread_setschedparam,
    (void *)&pthread_setspecific,    (void *)&sched_get_priority_max,    (void *)&sched_get_priority_min,
    (void *)&sched_yield,
};

static void CheckGthreads(void)
{
    unsigned i, missing = 0;
    for (i = 0; i < sizeof(gPmdGthreadsLink) / sizeof(gPmdGthreadsLink[0]); i++)
        if (gPmdGthreadsLink[i] == NULL)
            missing++;
    Platform_Log("[thread] gthreads entry points missing=%u\n", missing);
}

int main(int argc, char **argv)
{
    SceAppUtilInitParam init;
    SceAppUtilBootParam boot;
    unsigned char *rom;
    size_t romSize = 0;
    int foundAny;

    uint64_t tMain = sceKernelGetProcessTimeWide(), tPhase;

    (void)argc; (void)argv;
    sMainThread = sceKernelGetThreadId();
    memset(&init, 0, sizeof(init));
    memset(&boot, 0, sizeof(boot));
    sceAppUtilInit(&init, &boot);

    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);

    sceIoMkdir(DATA_DIR, 0777);
    sceIoRemove(LOG_PREV_PATH); /* the Vita does not overwrite on rename */
    if (sceIoRename(LOG_PATH, LOG_PREV_PATH) < 0)
        sceIoRename(DATA_DIR "/log.txt", LOG_PREV_PATH); /* the name up to 0.1.24 */
    sceIoRemove(DATA_DIR "/log.txt");
    sceIoRemove(DATA_DIR "/log_prev.txt");
    sLogStart = sceKernelGetProcessTimeWide();
    sLog = fopen(LOG_PATH, "w");
    Platform_Log("Pokemon Mystery Dungeon Red Vita %s (built %s %s)\n", PMD_PORT_VERSION, __DATE__, __TIME__);
    {
        SceDateTime now;
        if (sceRtcGetCurrentClockLocalTime(&now) >= 0)
            Platform_Log("[start] date %04d-%02d-%02d %02d:%02d:%02d (Vita clock)\n", now.year, now.month, now.day,
                         now.hour, now.minute, now.second);
    }
    LogSys("start");
    /* process time: from the start of the process (loading the 37 MiB of
     * the eboot's segments happens before main) */
    Platform_Log("[start] main reached after %u ms\n", (unsigned)(tMain / 1000));
    CheckGthreads();

    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
    tPhase = sceKernelGetProcessTimeWide();
    VideoInit();
    Platform_Log("[start] video init: %u ms\n", (unsigned)((sceKernelGetProcessTimeWide() - tPhase) / 1000));
    ShowProgress("ROM wird gelesen ... / reading the ROM ...");

    rom = LoadRom(&romSize, &foundAny);
    if (!rom) {
        ShowMessage("ROM nicht gefunden / ROM not found",
                    foundAny ? "Die .gba-Datei in ux0:data/pmd/ ist nicht Pokemon Mystery Dungeon - Red Rescue Team (32 MiB).\n"
                               "The .gba file in ux0:data/pmd/ is not Pokemon Mystery Dungeon - Red Rescue Team (32 MiB)."
                             : "Kopiere deine ROM (Pokemon Mystery Dungeon - Red Rescue Team, USA oder Europa) nach ux0:data/pmd/\n"
                               "Copy your ROM (Pokemon Mystery Dungeon - Red Rescue Team, USA or Europe) to ux0:data/pmd/");
        sceKernelExitProcess(0);
        return 0;
    }
    ShowProgress("Spieldaten werden geladen (beim ersten Start einige Sekunden) ...\nloading the game data (a few seconds on the first start) ...");
    tPhase = sceKernelGetProcessTimeWide();
    if (Port_LoadRom(rom, romSize) != 0) {
        ShowMessage("Fehler / Error", "Die Spieldaten konnten nicht geladen werden.\nGame data could not be loaded.");
        sceKernelExitProcess(0);
        return 0;
    }
    Platform_Log("[start] game data: %u ms\n", (unsigned)((sceKernelGetProcessTimeWide() - tPhase) / 1000));
    /* the note on another ROM version: only when the ROM was searched (first
     * start), not at every start with the same ROM (it held 4 s each time) */
    if (gPortAssetsCacheBuilt && (gPortAssetsMissing || gPortAssetsPartial)) {
        char buf[300];
        snprintf(buf, sizeof(buf),
                 "Andere ROM-Version: %u Datenbl\xc3\xb6" "cke nur teilweise, %u nicht gefunden (siehe pmdred-log.txt).\n"
                 "Other ROM version: %u data blocks matched partly, %u not found (see pmdred-log.txt).",
                 gPortAssetsPartial, gPortAssetsMissing, gPortAssetsPartial, gPortAssetsMissing);
        ShowProgress(buf);
        sceKernelDelayThread(4 * 1000 * 1000);
    }

    tPhase = sceKernelGetProcessTimeWide();
    AudioInit();
    Port_Init(); /* loads settings.ini */
    Platform_Log("[start] audio + settings: %u ms\n", (unsigned)((sceKernelGetProcessTimeWide() - tPhase) / 1000));
    gPortConfig.viewMode = gPortViewMode = PORT_VIEW_FULL; /* the Vita port always shows the Full View */
    Platform_Log("settings: view=%d style=%d frame=%d fps30=%d turbo=%d\n", gPortConfig.viewMode,
                 gPortConfig.displayStyle, gPortConfig.frame, gPortConfig.frameRate30, gPortConfig.turbo);
    if (Port_TextMultilingual() && gPortConfig.language < 0)
        ChooseLanguage();
    Platform_Log("settings: language=%d (multilingual ROM: %d)\n", gPortConfig.language, Port_TextMultilingual());
    if (!gPortConfig.menuHintShown) {
        sMenuHintFrames = 480;
        gPortConfig.menuHintShown = 1;
        Port_ConfigSave();
    }
    LogSettings("at the start");
    Platform_Log("[start] game starts after %u ms\n", (unsigned)(sceKernelGetProcessTimeWide() / 1000));
    Port_RunGame();

    SaveFlush();
    sceKernelExitProcess(0);
    return 0;
}
