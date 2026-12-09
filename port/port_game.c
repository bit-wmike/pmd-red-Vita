/*
 * Gameplay additions of the PMD port: control extras, cheats and quick
 * save / quick load (a snapshot of the whole game state).
 */
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <stdio.h>

#include "port/port.h"
#include "port/port_config.h"
#include "port/port_game.h"
#include "port/port_view.h"
#include "port/port_storage.h"
#include "port/port_cheats.h"

#ifndef PMD_PORT_VERSION
#define PMD_PORT_VERSION "dev"
#endif

/* ---------------------------------------------------------------- input */

static int sTurbo;

uint16_t Port_TranslateKeys(uint16_t keys)
{
    sTurbo = gPortConfig.turbo && (keys & PORT_KEY_TURBO);
    return keys & 0x3FF;
}

static int sSkipScene;

/* A scene the port runs through at once (the health and safety screen on
 * the Vita; on the host only with PMD_SKIP_WARNING, so that the test
 * scripts stay in step). */
void Port_SetSkipScene(int on)
{
#ifndef __vita__
    if (on && !getenv("PMD_SKIP_WARNING"))
        on = 0;
#endif
    if (on != sSkipScene)
        Platform_Log("skip scene: %s\n", on ? "on" : "off");
    sSkipScene = on;
}

int Port_SkipSceneActive(void)
{
    return sSkipScene;
}

int Port_TurboActive(void)
{
    return sTurbo || sSkipScene;
}

/* --------------------------------------------------------------- cheats */

void Port_ApplyCheats(void); /* port/port_cheats.c */

/* ------------------------------------------------------------- crumbs */

/* The last few things the game did (files opened, text looked up, scene
 * changes): the Vita writes them to crumbs.txt twice a second, so that a
 * crash without a usable core dump still leaves a trace. */
#define CRUMB_COUNT 24
#define CRUMB_LEN 72
static char sCrumbs[CRUMB_COUNT][CRUMB_LEN];
static unsigned sCrumbNext, sCrumbTotal;

void Port_Crumb(const char *fmt, ...)
{
    va_list ap;
    char *line = sCrumbs[sCrumbNext % CRUMB_COUNT];
    int n = snprintf(line, CRUMB_LEN, "%u ", Port_FrameCounter());
    va_start(ap, fmt);
    vsnprintf(line + n, CRUMB_LEN - n, fmt, ap);
    va_end(ap);
    sCrumbNext++;
    sCrumbTotal++;
}

/* The crumbs, oldest first, as text. */
int Port_CrumbText(char *buf, int size)
{
    unsigned i, from = sCrumbTotal > CRUMB_COUNT ? sCrumbNext - CRUMB_COUNT : 0;
    int n = 0;
    for (i = from; i < sCrumbNext && n < size - 1; i++)
        n += snprintf(buf + n, size - n, "%s\n", sCrumbs[i % CRUMB_COUNT]);
    return n < size ? n : size - 1; /* snprintf counts what did not fit */
}

/* ------------------------------------------------------ quick save/load */

#define STATE_MAGIC 0x53444D50u /* "PMDS" */

/* A quick save holds the game RAM, not the C stack: the game code that
 * runs on after a load is the code that was running when it was loaded.
 * That only fits when the game is in the same place as at the save: the
 * same scene (dungeon, town ...) and the same call depth at the frame
 * boundary (an open menu is a deeper call). Up to 0.1.26 a state from
 * another scene was loaded and crashed (e.g. in ground_weather.c). */
struct StateHeader {
    uint32_t magic;
    char build[48];
    uint32_t ramSize;
    int32_t scene;      /* PORT_SCENE_* at the save */
    uint32_t stackDepth; /* bytes from the top of the game stack */
    uint32_t shopState;  /* Port_CheatShopState() */
};

extern uintptr_t gPortStackBase; /* port/host_core.c */

/* The stack depth at the frame boundary, measured in Port_GameFrame (not
 * in DoSave/DoLoad: their own frames differ). */
static uint32_t sDepthNow;

static uint32_t StackDepth(void)
{
    return sDepthNow;
}

static const char *SceneWhere(int scene)
{
    switch (scene) {
        case PORT_SCENE_DUNGEON: return "im Dungeon";
        case PORT_SCENE_GROUND: return "in der Stadt/Basis";
        case PORT_SCENE_WORLDMAP: return "auf der Weltkarte";
        case PORT_SCENE_FRIENDMAP: return "auf der Freundesareal-Karte";
        default: return "im Menue";
    }
}

static int sRequest; /* 1 = save, 2 = load */
static int sRequestWait; /* frames the request has waited for an input frame */
static char sStateMessage[96];
static int sStateMessageFrames;

/* Quick save slots 1..3 (settings.ini save_slot): quicksave1.bin ..
 * quicksave3.bin. Up to 0.1.19 there was one file, quicksave.bin; slot 1
 * still loads it until slot 1 is saved for the first time. */
static int SaveSlot(void)
{
    int slot = gPortConfig.saveSlot;
    return slot < 1 ? 1 : (slot > 3 ? 3 : slot);
}

static void SlotFile(char *out, size_t size, int slot)
{
    snprintf(out, size, "quicksave%d.bin", slot);
}

static void BuildId(char out[48])
{
    memset(out, 0, 48);
    strncpy(out, PMD_PORT_VERSION " " __DATE__ " " __TIME__, 47);
}

static void DoSave(void)
{
    int slot = SaveSlot();
    char name[32], msg[64];
    unsigned char *ptr[16];
    size_t size[16], total = sizeof(struct StateHeader), n, i, off;
    unsigned char *buf;
    struct StateHeader *h;

    n = Port_GameRamRegions(ptr, size, 16);
    for (i = 0; i < n; i++)
        total += size[i];
    buf = (unsigned char *)malloc(total);
    if (!buf)
        return;
    h = (struct StateHeader *)buf;
    h->magic = STATE_MAGIC;
    BuildId(h->build);
    h->ramSize = (uint32_t)(total - sizeof(*h));
    h->scene = Port_ViewScene();
    h->stackDepth = StackDepth();
    h->shopState = Port_CheatShopState();
    off = sizeof(*h);
    for (i = 0; i < n; i++) {
        memcpy(buf + off, ptr[i], size[i]);
        off += size[i];
    }
    SlotFile(name, sizeof(name), slot);
    if (Platform_WriteFile(name, buf, total) == 0)
        snprintf(msg, sizeof(msg), "Schnellspeicherung gesichert (Platz %d)", slot);
    else
        snprintf(msg, sizeof(msg), "Schnellspeicherung fehlgeschlagen (Platz %d)", slot);
    Port_ShowMessage(msg);
    free(buf);
}

static void DoLoad(void)
{
    int slot = SaveSlot();
    char name[32], msg[80];
    unsigned char *ptr[16];
    size_t size[16], total = sizeof(struct StateHeader), n, i, off;
    unsigned char *buf;
    struct StateHeader *h;
    char build[48];

    n = Port_GameRamRegions(ptr, size, 16);
    for (i = 0; i < n; i++)
        total += size[i];
    buf = (unsigned char *)malloc(total);
    if (!buf)
        return;
    SlotFile(name, sizeof(name), slot);
    if (Platform_ReadFile(name, buf, total) != (long)total
        && (slot != 1 || Platform_ReadFile("quicksave.bin", buf, total) != (long)total)) {
        snprintf(msg, sizeof(msg), "Keine Schnellspeicherung vorhanden (Platz %d)", slot);
        Port_ShowMessage(msg);
        free(buf);
        return;
    }
    h = (struct StateHeader *)buf;
    BuildId(build);
    if (h->magic != STATE_MAGIC || memcmp(h->build, build, sizeof(build)) != 0 || h->ramSize != total - sizeof(*h)) {
        snprintf(msg, sizeof(msg), "Schnellspeicherung (Platz %d) stammt von einer anderen Version", slot);
        Port_ShowMessage(msg);
        free(buf);
        return;
    }
    if (h->scene != Port_ViewScene() || h->stackDepth != StackDepth()) {
        Platform_Log("[warn] quick load refused: saved in scene %d depth %u, now scene %d depth %u\n", (int)h->scene,
                     (unsigned)h->stackDepth, Port_ViewScene(), (unsigned)StackDepth());
        if (h->scene != Port_ViewScene())
            snprintf(msg, sizeof(msg), "Platz %d wurde %s gespeichert - nur dort laden", slot, SceneWhere(h->scene));
        else
            snprintf(msg, sizeof(msg), "Platz %d passt nicht zur jetzigen Spielsituation", slot);
        Port_ShowMessage(msg);
        free(buf);
        return;
    }
    Port_CheatShopRestore(h->shopState);
    off = sizeof(*h);
    for (i = 0; i < n; i++) {
        memcpy(ptr[i], buf + off, size[i]);
        off += size[i];
    }
    free(buf);
    HostDma_Reset();
    snprintf(msg, sizeof(msg), "Schnellspeicherung geladen (Platz %d)", slot);
    Port_ShowMessage(msg);
}

void Port_RequestQuickSave(void)
{
    sRequest = 1;
}

void Port_RequestQuickLoad(void)
{
    sRequest = 2;
}

void Port_ShowMessage(const char *text)
{
    strncpy(sStateMessage, text, sizeof(sStateMessage) - 1);
    sStateMessage[sizeof(sStateMessage) - 1] = 0;
    sStateMessageFrames = 120;
    Platform_Log("[event] %s\n", sStateMessage);
}

const char *Port_CurrentMessage(void)
{
    if (sStateMessageFrames <= 0)
        return NULL;
    sStateMessageFrames--;
    return sStateMessage;
}

int Port_InGameplay(void); /* port/port_cheats.c */

/* Called once per frame at the frame boundary (the game is halted). */
void Port_GameFrame(int mainLoop)
{
    static int depthLog = -1;
    volatile char here;
    sDepthNow = (uint32_t)(gPortStackBase - (uintptr_t)&here);
    if (depthLog < 0)
        depthLog = getenv("PMD_DEPTH_LOG") != NULL;
    if (depthLog)
        Platform_Log("depth %u scene %d\n", (unsigned)StackDepth(), Port_ViewScene());
    Port_ApplyCheats();

    if (sRequest) {
        /* A request waits for a frame in which the game waits for the
         * player's input: the game code is then always at the same place
         * (the RAM state fits the C stack). Up to 0.1.26 it ran at once,
         * also in the middle of animations and menus. */
        if (!Port_InGameplay()) {
            Port_ShowMessage("Schnellspeichern geht nur im laufenden Spiel");
            sRequest = 0;
        } else if (Port_InputFrameNow()) {
            if (sRequest == 1)
                DoSave();
            else
                DoLoad();
            sRequest = 0;
        } else if (++sRequestWait > 600) {
            Port_ShowMessage("Schnellspeichern/-laden nur, wenn die Spielfigur steuerbar ist");
            sRequest = 0;
        }
        if (!sRequest)
            sRequestWait = 0;
    }
}
