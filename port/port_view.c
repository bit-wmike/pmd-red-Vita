/*
 * Wide view and Full View ("Weitsicht") for the PMD port.
 *
 * The game keeps running for its 240x160 GBA screen: camera, scrolling,
 * logic and the HUD are untouched. The port always draws a frame of the
 * chosen size (400x240 in Full View, 282x160 in the wide view), so the zoom
 * never changes. The GBA screen sits at (dx, dy) inside it. In dungeon,
 * ground (town, base, cutscene) and map scenes the margins show more of the
 * same map; on every other screen (title, full-screen menus, pictures) the
 * GBA picture is centred and the margins stay black:
 *
 *  - Map layers (BG3, BG2 on two-layer maps): the game's VRAM tilemaps are
 *    only 32x32 tiles and only filled around the GBA screen, so the port
 *    builds its own tilemap rows for the whole window from the game's map
 *    data (dungeon cels, ground chunk mappings) and hands them to the
 *    renderer as "shadow" tilemaps.
 *  - UI layers (BG0 text/HUD, BG1 window fill and darkness): shown at the
 *    GBA screen position; outside it BG0 is blank and BG1 continues the
 *    darkness fill tile.
 *  - Objects: every OAM slot knows the true screen position of the sprite
 *    it holds (Port_SpriteStaged / Port_OamSlot), so coordinates beyond
 *    the 9/8-bit OAM range are recovered; sprites are shifted by (dx, dy).
 *    The game's culling is widened by gPortViewMargin*.
 *  - Windows (text-box shapes, darkness) and the HBlank table are shifted
 *    by (dx, dy); edges at the GBA screen border extend to the window border.
 *
 * Ground maps smaller than the window get a smaller, centred frame (same
 * zoom); the dungeon shows its out-of-bounds tile beyond the map, like the
 * game itself does.
 */
#include <stdlib.h>
#include <string.h>

#include "port/port.h"
#include "port/port_view.h"
#include "port/port_game.h"
#include "port/ppu/include/cpu/mode1.h"

#include "global.h"
#include "run_dungeon.h"
#include "dungeon_map_access.h"
#include "dungeon_util.h"
#include "structs/str_dungeon.h"
#include "structs/dungeon_entity.h"
#include "structs/map.h"
#include "structs/str_ground_bg.h"
#include "code_809D148.h"
#include "text_1.h"
#include "window_buffer.h"
#include "world_map.h"
#include "friend_areas_map.h"

struct WorldMap *Port_WorldMap(void);
extern GroundBg *gUnknown_3001B78; /* ground_weather.c: the weather's ground map */
#define PICTURE_W 480
#define PICTURE_H 320

int gPortViewMode = PORT_VIEW_FULL;
int gPortViewMarginLeft, gPortViewMarginRight, gPortViewMarginTop, gPortViewMarginBottom;

extern const Tile *gCurTilesetOobTile;

/* View of the frame being shown (latched at VBlank). */
static int sActive;
static int sWidth = PORT_GBA_W, sHeight = PORT_GBA_H;
static int sDx, sDy;
static int sContentW = PORT_GBA_W, sContentH = PORT_GBA_H;
static int sPictureMap; /* the current ground map is a GBA-screen picture (S02 ...) */
static int sPictureClamp; /* ... and its edge columns are repeated into the margins (title only) */ /* the part of the frame that shows the map */
static int sScene, sSceneLatched;
static uint32_t sSceneFrame;

/* Port-side tilemaps handed to the renderer: 32 ring rows of
 * MODE1_WS_SHADOW_COLS columns per BG. */
#define SHADOW_COLS MODE1_WS_SHADOW_COLS
static uint16_t sShadow[4][32 * SHADOW_COLS];
#define BLANK_ENTRY 0xFFFFu /* renderer: fully transparent */
#define DARK_ENTRY 0xF27Au  /* BG1 fill tile 0x27A, palette 15 (dark in dungeons, blank elsewhere) */

/* Per staged sprite / OAM slot: true GBA-screen position. */
static short sStagedX[128], sStagedY[128];
static short sSlotX[128], sSlotY[128];
static unsigned char sStagedUi[128], sSlotUi[128]; /* screen UI sprite: anchored at the frame's GBA rectangle */
int gPortSpriteWorld;
static int sUiDx, sUiDy; /* the GBA screen's place for UI layers: centred in the frame */

#define IO16(off) (*(volatile u16 *)(gHostIo + (off)))

/* ------------------------------------------------------------ hooks */

void Port_ViewSceneFrame(int scene)
{
    if (scene != sScene)
        Port_Crumb("scene %d", scene);
    sScene = scene;
    sSceneFrame = Port_FrameCounter();
}

int Port_ViewScene(void)
{
    return sScene;
}

void Port_ViewWorldShift(int *dx, int *dy)
{
    *dx = sDx;
    *dy = sDy;
}

int Port_ViewSceneShown(void)
{
    return sSceneLatched;
}

void Port_SpriteStaged(int index, int x, int y)
{
    if (index < 0 || index >= 128)
        return;
    sStagedX[index] = (short)x;
    sStagedY[index] = (short)y;
}

void Port_SpriteStagedUi(int index, int ui)
{
    if (index >= 0 && index < 128)
        sStagedUi[index] = (unsigned char)ui;
}

static uint32_t sSlotFrame[128]; /* the frame a slot was last staged in */

void Port_OamSlot(int slot, int index)
{
    if (slot < 0 || slot >= 128)
        return;
    if (index < 0 || index >= 128) {
        sSlotX[slot] = PORT_GBA_W / 2;
        sSlotY[slot] = PORT_GBA_H / 2;
        sSlotUi[slot] = 0;
        sSlotFrame[slot] = 0; /* parked by the game: GBA rules */
        return;
    }
    sSlotX[slot] = sStagedX[index];
    sSlotY[slot] = sStagedY[index];
    sSlotUi[slot] = sStagedUi[index];
    sSlotFrame[slot] = Port_FrameCounter() + 1;
}

int Port_ViewWidth(void)
{
    return sActive ? sWidth : PORT_GBA_W;
}

int Port_ViewHeight(void)
{
    return sActive ? sHeight : PORT_GBA_H;
}

int Port_ViewZoomHeight(void)
{
    return Port_ViewHeight();
}

/* ------------------------------------------------------------ sizing */

static void SizeForMode(int mode, int *w, int *h)
{
    switch (mode) {
        case PORT_VIEW_WIDE:
            *w = PORT_VIEW_WIDE_W;
            *h = PORT_GBA_H;
            break;
        case PORT_VIEW_FULL:
            *w = PORT_VIEW_FULL_W;
            *h = PORT_VIEW_FULL_H;
            break;
        default:
            *w = PORT_GBA_W;
            *h = PORT_GBA_H;
            break;
    }
}

/* Offset of the window start before the GBA screen along one axis (>= 0),
 * for a window that must stay inside a map of size `room`. */
static int WindowOffset(int cam, int screen, int window, int room)
{
    int extra = window - screen;
    int start = cam - extra / 2;
    int off;
    if (room > 0) {
        if (start > room - window)
            start = room - window;
        if (start < 0)
            start = 0;
    }
    off = cam - start;
    if (off < 0)
        off = 0;
    if (off > extra)
        off = extra;
    return off;
}

static int ClampToRoom(int size, int room, int gba)
{
    if (room > 0 && size > room)
        size = room;
    if (size < gba)
        size = gba;
    return size;
}

/* Is a DMA channel set to run at every HBlank (a per-line effect)? */
static int HBlankDmaActive(void)
{
    static const unsigned cnt[3] = {0x0C6, 0x0D2, 0x0DE}; /* DMA1..3 CNT_H */
    unsigned k;
    for (k = 0; k < 3; k++) {
        uint16_t v;
        memcpy(&v, gHostIo + cnt[k], 2);
        if ((v & 0x8000) && ((v >> 12) & 3) == 2)
            return 1;
    }
    return 0;
}

/* Is the dungeon darkness in effect? Then the game fills its BG1 tilemap
 * with the dark tile 0x27A (the window around the player cuts a hole);
 * on a lit floor BG1 holds other entries. The four corners are sampled. */
static int DarknessActive(void)
{
    uint16_t cnt, entry, dispcnt, winout;
    unsigned base, dark = 0, k;
    static const unsigned char corners[4][2] = {{0, 0}, {29, 0}, {0, 19}, {29, 19}};
    /* with windows on, the margins count as "outside": BG1 shows there only
     * if WINOUT lets it (dark floors: yes, the hole around the player is the
     * window; lit floors: empty windows and WINOUT hides BG1) */
    memcpy(&dispcnt, gHostIo + 0x00, 2);
    memcpy(&winout, gHostIo + 0x4A, 2);
    if (dispcnt & 0x6000)
        return (winout & 2) != 0;
    memcpy(&cnt, gHostIo + 0x0A, 2); /* BG1CNT */
    base = ((cnt >> 8) & 31) * 0x800;
    for (k = 0; k < 4; k++) {
        memcpy(&entry, gHostVram + base + (corners[k][1] * 32 + corners[k][0]) * 2, 2);
        if ((entry & 0x3FF) == 0x27A)
            dark++;
    }
#ifndef __vita__
    if (getenv("PMD_DARK_DEBUG") && Port_FrameCounter() % 300 == 0) {
        uint16_t io[8];
        memcpy(io, gHostIo, 16);
        Platform_Log("dark: frame %u dispcnt %04x bg1cnt %04x base %x corners dark %u win0h %04x win0v %04x win1h %04x win1v %04x winin %04x winout %04x\n",
                     Port_FrameCounter(), io[0], cnt, base, dark, *(uint16_t *)(gHostIo + 0x40), *(uint16_t *)(gHostIo + 0x44),
                     *(uint16_t *)(gHostIo + 0x42), *(uint16_t *)(gHostIo + 0x46), *(uint16_t *)(gHostIo + 0x48), *(uint16_t *)(gHostIo + 0x4A));
    }
#endif
    return dark >= 3;
}

/* A map of one flat chunk (the black dream scenes): nothing to extend,
 * the GBA screen stays centred so that the game's centred text is. */
static int UniformMap(const MapRender *mr)
{
    static const u16 *lastChunks;
    static int lastW, lastH, lastResult;
    const u16 *chunks = mr->chunkMappings[0], *tiles = mr->tileMappings;
    int dim = mr->chunkDimensions == CHUNK_DIMENSIONS_2x2 ? 2 : 3;
    int cx, cy, k, w = mr->widthChunks, h = mr->heightChunks;
    if (chunks == NULL || tiles == NULL || w <= 0 || h <= 0 || w > 64)
        return 0;
    if (chunks == lastChunks && w == lastW && h == lastH && (Port_FrameCounter() & 31) != 0)
        return lastResult;
    lastChunks = chunks;
    lastW = w;
    lastH = h;
    lastResult = 0;
    for (cy = 0; cy < h; cy++)
        for (cx = 0; cx < w; cx++)
            if (chunks[cy * 64 + cx] != chunks[0])
                return 0;
    for (k = 1; k < dim * dim; k++)
        if (tiles[chunks[0] * 9 + k] != tiles[chunks[0] * 9])
            return 0;
    lastResult = 1;
    return 1;
}

/* The title screen (S02), the health warning (S05) and S06 are ground maps
 * made for the 240x160 screen, wider than it (the title pans) and with
 * stray rows below: shown at the map's width and the GBA screen's rows. */
static int PictureMapName(const char *name)
{
    size_t n = strlen(name);
    return n >= 4 && name[0] == 'S' && name[1] >= '0' && name[1] <= '9' && name[2] >= '0' && name[2] <= '9' && name[n - 1] == 'c';
}


/* The ground map's camera (top-left of the GBA screen) and map size. */
static int GroundInfo(int *camX, int *camY, int *mapW, int *mapH, int *wrap)
{
    GroundBg *g = gGroundMapDungeon_3001B70;
    PixelPos cam;
    sPictureMap = 0;
    sPictureClamp = 0;
    if (g == NULL || g->unk474 <= 0 || g->mapRender[0].chunkDimensions == 0)
        return 0;
    if (!sub_809D248(&cam))
        return 0;
    if (UniformMap(&g->mapRender[0]))
        return 0;
    if (g->bpcFile != NULL && g->bpcFile->file != NULL && g->bpcFile->file->name != NULL) {
        /* S03 (the world map the intro flies over) streams its tiles into
         * the GBA window only: a GBA-sized picture */
        if (strncmp((const char *)g->bpcFile->file->name, "S03", 3) == 0)
            return 0;
        if (PictureMapName((const char *)g->bpcFile->file->name)) {
            sPictureMap = 1;
            sPictureClamp = strncmp((const char *)g->bpcFile->file->name, "S02", 3) == 0;
        }
    }
    *camX = cam.x;
    *camY = cam.y;
    *mapW = g->mapRender[0].mapSizePixels.x;
    *mapH = g->mapRender[0].mapSizePixels.y;
    *wrap = g->mapRender[0].wrapAround;
    return 1;
}

void Port_ViewBeforeLogicEnd(void)
{
}

/* The width of an OBJ from its shape and size (attr0 bits 14-15, attr1
 * bits 14-15). */
static int ObjWidth(unsigned a0, unsigned a1)
{
    static const unsigned char w[3][4] = {{8, 16, 32, 64}, {16, 32, 32, 64}, {8, 8, 16, 32}};
    unsigned shape = (a0 >> 14) & 3, size = (a1 >> 14) & 3;
    return shape < 3 ? w[shape][size] : 0;
}

static int ObjHeight(unsigned a0, unsigned a1)
{
    static const unsigned char h[3][4] = {{8, 16, 32, 64}, {8, 8, 16, 32}, {16, 32, 32, 64}};
    unsigned shape = (a0 >> 14) & 3, size = (a1 >> 14) & 3;
    return shape < 3 ? h[shape][size] : 0;
}

/* A screen UI sprite entirely outside the GBA screen (the game parks the
 * dialogue arrow and menu cursors at y 160 and below): the GBA does not
 * show it, the frame's margin must not either. Not in dungeons: there many
 * world sprites (shadows, items, status icons) go through AddSprite and
 * fill the margins on purpose. */
static int UiSpriteOffScreen(int slot)
{
    uint16_t a0, a1;
    int x, y, w, h;
    memcpy(&a0, gHostOam + slot * 8, 2);
    memcpy(&a1, gHostOam + slot * 8 + 2, 2);
    if ((a0 & 0x0300) == 0x0200)
        return 0; /* hidden anyway */
    w = ObjWidth(a0, a1);
    h = ObjHeight(a0, a1);
    if (a0 & 0x0200) { /* affine, double size */
        w *= 2;
        h *= 2;
    }
    y = sSlotY[slot] + (((int)(a0 & 0xFF) - sSlotY[slot] + 128) & 255) - 128;
    x = sSlotX[slot] + (((int)(a1 & 0x1FF) - sSlotX[slot] + 256) & 511) - 256;
    return y >= PORT_GBA_H || y + h <= 0 || x >= PORT_GBA_W || x + w <= 0;
}

/* OAM slot dst = slot src moved to GBA x (the renderer reads x from OAM,
 * the base coordinate only resolves the 9-bit wrap). */
static unsigned char sSavedObj[128][6]; /* OAM entries borrowed for copies, restored after drawing */
static unsigned char sSavedSlot[128];
static int sSavedCount;

static void CopyObjAt(int dst, int src, int x)
{
    uint16_t a1;
    if (sSavedCount < 128) {
        memcpy(sSavedObj[sSavedCount], gHostOam + dst * 8, 6);
        sSavedSlot[sSavedCount++] = (unsigned char)dst;
    }
    memcpy(gHostOam + dst * 8, gHostOam + src * 8, 6);
    memcpy(&a1, gHostOam + dst * 8 + 2, 2);
    a1 = (uint16_t)((a1 & ~0x1FFu) | ((unsigned)x & 0x1FFu));
    memcpy(gHostOam + dst * 8 + 2, &a1, 2);
}

/* The title screen's sea is a row of equal sprites, spaced by their width,
 * that covers the GBA screen and a bit more; in the Full View the row is
 * continued to the frame's edges with copies in unused OAM slots. */
static void ExtendSpriteRows(void)
{
    int i, j, free = 127;
    for (i = 0; i < 128; i++) {
        unsigned a0, a1, a2;
        int w, x, left, right, n = 0, x0;
        memcpy(&a0, gHostOam + i * 8, 2);
        a0 &= 0xFFFF;
        memcpy(&a1, gHostOam + i * 8 + 2, 2);
        a1 &= 0xFFFF;
        memcpy(&a2, gHostOam + i * 8 + 4, 2);
        a2 &= 0xFFFF;
        if ((a0 & 0x300) != 0 || (a0 & 0xFF) >= 160 || !virtuappu_mode1_obj_staged[i])
            continue; /* hidden, affine or not placed this frame */
        w = ObjWidth(a0, a1);
        if (w < 16)
            continue;
        /* the row: same line, size and tiles, x = base + k * w */
        left = right = x0 = sSlotX[i];
        for (j = 0; j < 128; j++) {
            unsigned b0 = 0, b1 = 0, b2 = 0;
            memcpy(&b0, gHostOam + j * 8, 2);
            memcpy(&b1, gHostOam + j * 8 + 2, 2);
            memcpy(&b2, gHostOam + j * 8 + 4, 2);
            if (!virtuappu_mode1_obj_staged[j] || b0 != a0 || (b1 & 0xFE00) != (a1 & 0xFE00) || b2 != a2 || sSlotY[j] != sSlotY[i])
                continue;
            x = sSlotX[j];
            if ((x - x0) % w != 0)
                continue;
            n++;
            if (x < left)
                left = x;
            if (x > right)
                right = x;
        }
        if (n < 4 || sSlotX[i] != left)
            continue; /* not a row, or not its first sprite: handled once */
        /* copies to the left and right of the row, into free slots */
        for (x = left - w; x + w > -sUiDx; x -= w) {
            while (free >= 0 && (virtuappu_mode1_obj_staged[free] || ((gHostOam[free * 8] & 0xFF) < 160 && !(gHostOam[free * 8 + 1] & 2))))
                free--;
            if (free < 0)
                return;
            CopyObjAt(free, i, x);
            sSlotX[free] = (short)x;
            sSlotY[free] = sSlotY[i];
            sSlotUi[free] = sSlotUi[i];
            virtuappu_mode1_obj_staged[free] = 1;
            virtuappu_mode1_obj_base_x[free] = (int16_t)x;
            virtuappu_mode1_obj_base_y[free] = sSlotY[i];
            virtuappu_mode1_obj_dx[free] = virtuappu_mode1_obj_dx[i];
            virtuappu_mode1_obj_dy[free] = virtuappu_mode1_obj_dy[i];
        }
        for (x = right + w; x < sWidth - sUiDx; x += w) {
            while (free >= 0 && (virtuappu_mode1_obj_staged[free] || ((gHostOam[free * 8] & 0xFF) < 160 && !(gHostOam[free * 8 + 1] & 2))))
                free--;
            if (free < 0)
                return;
            CopyObjAt(free, i, x);
            sSlotX[free] = (short)x;
            sSlotY[free] = sSlotY[i];
            sSlotUi[free] = sSlotUi[i];
            virtuappu_mode1_obj_staged[free] = 1;
            virtuappu_mode1_obj_base_x[free] = (int16_t)x;
            virtuappu_mode1_obj_base_y[free] = sSlotY[i];
            virtuappu_mode1_obj_dx[free] = virtuappu_mode1_obj_dx[i];
            virtuappu_mode1_obj_dy[free] = virtuappu_mode1_obj_dy[i];
        }
    }
}

/* After drawing: the borrowed OAM entries get their contents back (the
 * game does not rewrite unused entries every frame) and lose the port's
 * placement. */
void Port_ViewAfterRender(void)
{
    while (sSavedCount > 0) {
        int slot = sSavedSlot[--sSavedCount];
        memcpy(gHostOam + slot * 8, sSavedObj[sSavedCount], 6);
        virtuappu_mode1_obj_staged[slot] = 0;
    }
}

/* Called after the game's VBlank handler: the registers and OAM it has just
 * written are what the next rendered frame shows. */
/* ------------------------------------------------------------ docked UI
 * The GBA screen's UI sits in the frame's centre (sUiDx/sUiDy).
 * (1) A block of text boxes at the GBA screen's bottom (dialogue, dungeon
 * messages, item info with the portrait or Yes/No menu above it) is moved
 * down to the frame's bottom edge: the renderer takes BG0/BG1 and WIN0 of
 * those lines from the GBA line given by virtuappu_mode1_ui_map; UI sprites
 * in the block move with it.
 * (2) Dungeon HUD: BG0 ink outside text boxes (status line, minimap) moves
 * to the frame's top-left corner (whole 8x8 cells in the BG0 shadow
 * tilemap, so a menu box is never split); the minimap's sprites go along.
 * (3) A block of boxes near the GBA screen's top (item info, the mailbox
 * menu, a dungeon menu under the status line) moves up to the frame's top
 * edge the same way; frame lines it leaves sample empty rows beyond line
 * 160, where the HUD can still show.
 * Host: PMD_DOCK bits 1 bottom, 2 HUD, 4 top (default 7, 0 off). */
static uint16_t sWin0h[PORT_GBA_H]; /* WIN0H per GBA line (text boxes), latched at VBlank */
static int sWinOn;
static int sDockTop = PORT_GBA_H, sDockEnd; /* for the log: bottom block [sDockTop, 160); HUD cell rows moved (0 = HUD stays) */
#define DOCK_GAP 24     /* empty lines that end a block (portrait above its box: ~12, name field above the keyboard: ~16) */
#define DOCK_BOTTOM 150 /* a bottom block reaches at least this line */
#define DOCK_MIN_TOP 40 /* ... and starts no higher (bigger menus stay) */
#define DOCK_STEP 8     /* px per frame when the shift changes under a block */
#define DOCK_HOLD 64    /* frames a block's highest line is remembered (blinking cursors) */
static int sDockShift, sDockHad; /* current bottom shift; a bottom block was there last frame */
static int sDockMinTop = PORT_GBA_H, sDockMinAge;
static uint32_t sDockSig;
#define DOCK_TOP_START 32 /* a top block starts at or above this line */
#define DOCK_TOP_END 128  /* ... and ends above this line (bigger menus stay) */
static int sTopShift, sTopHad, sTopMaxEnd, sTopMaxAge, sDockTopEnd;

/* BG0 cells by VRAM row/column (dungeon): ink, inside a text box, HUD */
#define CELL_INK 1
#define CELL_BOX 2
#define CELL_HUD 4
static unsigned char sCell[32][32];
static int sHud;                         /* HUD cells found this frame */
static int sHudRect[4], sCand, sCandRect[4]; /* GBA pixel rectangles (x0, x1, y0, y1) of the HUD and of the candidates */
#define CELL_CAND 8
#define CELL_MAP 16 /* palette 14: the minimap (and the floor's title) */
#define CELL_STAT 32 /* a status line glyph: GBA row 0, tiles 0x280..0x2D7 (box borders: 0x297, 0x2D8 on) */
static int sHudMaxRow;                   /* lowest GBA cell row with HUD ink */
static int sHudHold;                     /* the HUD moved in the frame before */
static int sStat, sStatRect[4];          /* the status line's cells this frame */
static int sHudMoved;                    /* the HUD shows at the frame's top-left this frame */

static int DockMode(void)
{
#ifndef __vita__
    static int mode = -1;
    if (mode < 0)
        mode = getenv("PMD_DOCK") ? atoi(getenv("PMD_DOCK")) : 7;
    return mode;
#else
    return 7;
#endif
}

/* GBA rectangle of OAM slot i (base-resolved like the renderer). */
static int SlotRect(int slot, int *x0, int *x1, int *y0, int *y1)
{
    uint16_t a0, a1;
    int w, h;
    memcpy(&a0, gHostOam + slot * 8, 2);
    memcpy(&a1, gHostOam + slot * 8 + 2, 2);
    if ((a0 & 0x0300) == 0x0200)
        return 0;
    w = ObjWidth(a0, a1);
    h = ObjHeight(a0, a1);
    if (a0 & 0x0200) {
        w *= 2;
        h *= 2;
    }
    *y0 = sSlotY[slot] + (((int)(a0 & 0xFF) - sSlotY[slot] + 128) & 255) - 128;
    *y1 = *y0 + h;
    *x0 = sSlotX[slot] + (((int)(a1 & 0x1FF) - sSlotX[slot] + 256) & 511) - 256;
    *x1 = *x0 + w;
    return 1;
}

/* A screen UI sprite that may move with a docked block (in a dungeon, world
 * sprites also come through AddSprite: only priority 0 counts there). */
static int DockSprite(int slot)
{
    uint16_t a2;
    if (!virtuappu_mode1_obj_staged[slot] || !sSlotUi[slot] || virtuappu_mode1_obj_dy[slot] == 0x3000)
        return 0;
    memcpy(&a2, gHostOam + slot * 8 + 4, 2);
    return sSceneLatched != PORT_SCENE_DUNGEON || ((a2 >> 10) & 3) == 0;
}

/* A UI sprite on the HUD (the minimap's player dot): its centre within the
 * HUD's rectangle and not on or next to a text box (a menu's tab arrow). */
static int HudSprite(int slot, int mask)
{
    int x0, x1, y0, y1, cx, cy, row, col, dr, dc;
    const int *r = mask & CELL_HUD ? sHudRect : sCandRect;
    if (!(mask & CELL_HUD ? sHud : sCand) || !DockSprite(slot) || !SlotRect(slot, &x0, &x1, &y0, &y1))
        return 0;
    cx = (x0 + x1) / 2;
    cy = (y0 + y1) / 2;
    if (cx < r[0] - 8 || cx >= r[1] + 8 || cy < r[2] - 8 || cy >= r[3] + 8)
        return 0;
    row = (cy + (IO16(0x12) & 0x1FF)) >> 3;
    col = (cx + (IO16(0x10) & 0x1FF)) >> 3;
    for (dr = -1; dr <= 1; dr++)
        for (dc = -1; dc <= 1; dc++)
            if (sCell[(row + dr) & 31][(col + dc) & 31] & CELL_BOX)
                return 0;
    return 1;
}

static int TileInk(const uint8_t *chars, uint16_t e)
{
    uint32_t t[8];
    memcpy(t, chars + (e & 0x3FF) * 32, 32);
    return (t[0] | t[1] | t[2] | t[3] | t[4] | t[5] | t[6] | t[7]) != 0;
}

/* Dungeon: sorts BG0's visible cells into ink and text-box cells; ink
 * outside the boxes becomes a HUD candidate (CELL_CAND). Returns 1 if any. */
static void RectAdd(int *r, int first, int gx, int gy)
{
    if (first) {
        r[0] = gx;
        r[1] = gx + 8;
        r[2] = gy;
    }
    r[0] = gx < r[0] ? gx : r[0];
    r[1] = gx + 8 > r[1] ? gx + 8 : r[1];
    r[3] = gy + 8;
}

static int ScanHud(void)
{
    uint16_t dispcnt = IO16(0), cnt = IO16(0x08);
    int hofs = IO16(0x10) & 0x1FF, vofs = IO16(0x12) & 0x1FF;
    const uint8_t *chars = gHostVram + ((cnt >> 2) & 3) * 0x4000;
    const uint16_t *map = (const uint16_t *)(gHostVram + ((cnt >> 8) & 31) * 0x800);
    int gr, vcol, y, any = 0;

    sHud = sCand = 0;
    memset(sCell, 0, sizeof(sCell));
    if (!(DockMode() & 2) || sSceneLatched != PORT_SCENE_DUNGEON || gDungeon == NULL || !sActive || !sWinOn ||
        (cnt & 0xC080) != 0 || !(dispcnt & 0x0100) || (vofs & 7) != 0 || (sUiDy & 7) != 0 || sUiDy < 8 || sUiDx < 8)
        return 0;
    for (gr = 0; gr < PORT_GBA_H / 8; gr++) {
        int row = (gr + (vofs >> 3)) & 31;
        for (vcol = 0; vcol < 32; vcol++) {
            int gx = (vcol * 8 - hofs) & 255, flag;
            if (gx > 248)
                gx -= 256;
            if (gx >= PORT_GBA_W || (hofs == 0 && vcol == 0))
                continue;
            flag = TileInk(chars, map[row * 32 + vcol]) ? CELL_INK : 0;
            if ((map[row * 32 + vcol] >> 12) == 14)
                flag |= CELL_MAP;
            if (gr == 0 && (flag & CELL_INK) && (map[row * 32 + vcol] & 0x3FF) >= 0x280 && (map[row * 32 + vcol] & 0x3FF) < 0x2D8)
                flag |= CELL_STAT;
            if (dispcnt & 0x2000) {
                for (y = gr * 8; y < gr * 8 + 8; y++) {
                    int l = sWin0h[y] >> 8, r = sWin0h[y] & 0xFF;
                    if (l != r && (l < r ? (gx < r && gx + 8 > l) : (gx < r || gx + 8 > l))) {
                        flag |= CELL_BOX;
                        break;
                    }
                }
            }
            if ((flag & (CELL_INK | CELL_BOX)) == CELL_INK || (flag & CELL_STAT)) {
                flag |= CELL_CAND;
                RectAdd(sCandRect, !any, gx, gr * 8);
                any = 1;
            }
            sCell[row][vcol] = (unsigned char)flag;
        }
    }
    sCand = any;
    return any;
}

/* Picks the HUD among the candidates: the status line (its own glyph
 * tiles, wherever boxes are) and the minimap (palette-14 ink outside the
 * boxes; stays as a whole when part of it lies inside a box). Other ink
 * outside boxes (a menu's tab or border sticking out of its window) is
 * not HUD and stays with its menu. The floor's title (palette 14, no
 * status line, after frames without ink) never moves. Sets sHud and the
 * rectangle. */
static void PickHud(void)
{
    int hofs = IO16(0x10) & 0x1FF, vofs = IO16(0x12) & 0x1FF;
    int gr, vcol, minimap = 1, hasStatus = 0, hasMap = 0;

    sHud = 0;
    for (gr = 0; gr < PORT_GBA_H / 8; gr++) {
        int row = (gr + (vofs >> 3)) & 31;
        for (vcol = 0; vcol < 32; vcol++) {
            unsigned char f = sCell[row][vcol];
            if (f & CELL_STAT)
                hasStatus = 1;
            else if ((f & (CELL_MAP | CELL_INK | CELL_BOX)) == (CELL_MAP | CELL_INK | CELL_BOX))
                minimap = 0;
            else if ((f & (CELL_MAP | CELL_CAND)) == (CELL_MAP | CELL_CAND))
                hasMap = 1;
        }
    }
    minimap = minimap && hasMap && (hasStatus || sHudHold);
    sStat = 0;
    for (gr = 0; gr < PORT_GBA_H / 8; gr++) {
        int row = (gr + (vofs >> 3)) & 31;
        for (vcol = 0; vcol < 32; vcol++) {
            unsigned char f = sCell[row][vcol];
            int gx = (vcol * 8 - hofs) & 255;
            if (!(f & CELL_STAT) && !((f & (CELL_MAP | CELL_CAND)) == (CELL_MAP | CELL_CAND) && minimap))
                continue;
            if (gx > 248)
                gx -= 256;
            if (f & CELL_STAT) {
                RectAdd(sStatRect, !sStat, gx, gr * 8);
                sStat = 1;
            }
            sCell[row][vcol] |= CELL_HUD;
            RectAdd(sHudRect, !sHud, gx, gr * 8);
            sHudMaxRow = gr;
            sHud = 1;
        }
    }
    sHudHold = sHud;
}

/* Lines of the GBA screen with UI: a text box (WIN0), BG0 pixels (text,
 * borders, portraits) or a UI sprite; not the cells flagged in skip (and
 * the sprites on them). 0 = BG0 layout not understood. */
static int UiLines(unsigned char ui[PORT_GBA_H], int skip)
{
    uint16_t dispcnt = IO16(0), cnt = IO16(0x08);
    int hofs = IO16(0x10) & 0x1FF, vofs = IO16(0x12) & 0x1FF;
    const uint8_t *chars = gHostVram + ((cnt >> 2) & 3) * 0x4000;
    const uint16_t *map = (const uint16_t *)(gHostVram + ((cnt >> 8) & 31) * 0x800);
    int s, c, i;

    if ((cnt & 0xC080) != 0)
        return 0; /* 8bpp or a big map: not the text canvas */
    for (s = 0; s < PORT_GBA_H; s++) {
        uint16_t w = sWin0h[s];
        ui[s] = (dispcnt & 0x2000) && (w >> 8) != (w & 0xFF);
        if (ui[s] || !(dispcnt & 0x0100))
            continue;
        {
            int y = (s + vofs) & 255, row = y >> 3;
            for (c = 0; c < 31 && !ui[s]; c++) {
                int vcol = ((hofs >> 3) + c) & 31;
                uint16_t e = map[row * 32 + vcol];
                int py = (e & 0x800) ? 7 - (y & 7) : (y & 7);
                uint32_t bits;
                if (hofs == 0 && vcol == 0)
                    continue; /* the black edge tile, not part of the picture */
                if (c == 30 && (hofs & 7) == 0)
                    break;
                if (sCell[row][vcol] & skip)
                    continue;
                memcpy(&bits, chars + (e & 0x3FF) * 32 + py * 4, 4);
                ui[s] = bits != 0;
            }
        }
    }
    for (i = 0; i < 128; i++) {
        int x0, x1, y0, y1, y;
        if (!DockSprite(i) || (skip && HudSprite(i, skip)) || !SlotRect(i, &x0, &x1, &y0, &y1))
            continue;
        for (y = y0 < 0 ? 0 : y0; y < y1 && y < PORT_GBA_H; y++)
            ui[y] = 1;
    }
    return 1;
}

/* The bottom block's first line (PORT_GBA_H: none, 0: UI up to the top);
 * *lowest = its last line. */
static int BottomBlock(const unsigned char ui[PORT_GBA_H], int *lowest)
{
    /* while gliding back, a block that left the bottom still counts */
    int limit = sDockShift > 0 ? 0 : DOCK_BOTTOM, s, t, gap;
    for (s = PORT_GBA_H - 1; s >= limit && !ui[s]; s--)
        ;
    *lowest = s;
    if (s < limit)
        return PORT_GBA_H;
    for (t = s, gap = 0; s >= 0; s--) {
        if (ui[s]) {
            t = s;
            gap = 0;
        } else if (++gap >= DOCK_GAP) {
            break;
        }
    }
    return s >= 0 ? t : 0;
}

/* The top block: UI from near GBA line 0 down to a gap; returns its end
 * (first line after it), 0 for none, PORT_GBA_H when it runs to the
 * bottom; *first = its first line. */
static int TopBlock(const unsigned char ui[PORT_GBA_H], int *first)
{
    /* while gliding back, a block that left the top still counts */
    int limit = sTopShift > 0 ? PORT_GBA_H : DOCK_TOP_START, s, e, gap;
    for (s = 0; s < limit && !ui[s]; s++)
        ;
    *first = s;
    if (s >= limit)
        return 0;
    for (e = s + 1, gap = 0; s < PORT_GBA_H; s++) {
        if (ui[s]) {
            e = s + 1;
            gap = 0;
        } else if (++gap >= DOCK_GAP) {
            break;
        }
    }
    return s < PORT_GBA_H ? e : PORT_GBA_H;
}

/* A shift that glides by DOCK_STEP to its target while the block stays,
 * jumps for a new block (or a new box set that wants more shift). */
static int Glide(int shift, int target, int had, int sigChanged)
{
    if (!had || (sigChanged && target > shift))
        return target;
    if (shift < target)
        return shift + DOCK_STEP < target ? shift + DOCK_STEP : target;
    if (shift > target)
        return shift - DOCK_STEP > target ? shift - DOCK_STEP : target;
    return shift;
}

/* Moves the HUD's cells in the BG0 shadow tilemap dc cells to the left and
 * to the rows that show them sUiDy lines higher: GBA line g appears at
 * frame line g; map[] = the GBA line (or virtual line >= 160) each frame
 * line samples. Frame lines from skipFrom on (the bottom block) are left
 * out. */
static void MoveHud(int dc, int cols, const int16_t *map, int skipFrom)
{
    static struct { unsigned char row, col; uint16_t entry; } moved[32 * SHADOW_COLS];
    int hofs = IO16(0x10) & 0x1FF, vofs = IO16(0x12) & 0x1FF;
    int fine = (hofs - sUiDx) & 7;
    uint16_t *shadow = sShadow[0];
    int n = 0, r, c, k;

    for (r = 0; r < 32; r++) {
        for (c = 0; c < cols; c++) {
            int vcol = ((8 * c - fine - sUiDx + hofs) >> 3) & 31;
            uint16_t *cell = shadow + r * SHADOW_COLS + c;
            if (!(sCell[r][vcol] & CELL_HUD) || *cell == BLANK_ENTRY)
                continue;
            moved[n].row = (unsigned char)r;
            moved[n].col = (unsigned char)c;
            moved[n].entry = *cell;
            n++;
            *cell = BLANK_ENTRY;
        }
    }
    for (k = 0; k < n; k++) {
        int gr = (moved[k].row - (vofs >> 3)) & 31, cd = moved[k].col - dc, line, last = -1;
        if (cd < 0)
            continue;
        for (line = gr * 8; line < gr * 8 + 8 && line < skipFrom && line < sHeight; line++) {
            int rd = ((map[line] + vofs) >> 3) & 31, vcol;
            uint16_t *cell;
            if (rd == last)
                continue;
            last = rd;
            cell = shadow + rd * SHADOW_COLS + cd;
            /* other ink already there stays on top */
            vcol = ((8 * cd - fine - sUiDx + hofs) >> 3) & 31;
            if (*cell != BLANK_ENTRY && (sCell[rd][vcol] & CELL_INK) && !(sCell[rd][vcol] & CELL_HUD))
                continue;
            *cell = moved[k].entry;
        }
    }
}

static uint32_t WindowSig(void)
{
    uint32_t sig = 2166136261u;
    int i;
    for (i = 0; i < PORT_GBA_H; i++)
        sig = (sig ^ sWin0h[i]) * 16777619u;
    return sig;
}

static void Dock(void)
{
    unsigned char ui[PORT_GBA_H];
    int mode = DockMode(), shift = sHeight - sUiDy - PORT_GBA_H;
    int top = PORT_GBA_H, lowest = -1, hud = 0, line, i, sigChanged, skip = 0;
    int end = 0, first = 0, topShift = sUiDy; /* the top block [first, end) */
    int cols = sWidth / 8 + 2 > SHADOW_COLS ? SHADOW_COLS : sWidth / 8 + 2;
    uint32_t sig;

    virtuappu_mode1_ui_map_active = 0;
    sDockTop = PORT_GBA_H;
    sDockEnd = 0;
    sHudMoved = 0;
    {
        int ok = mode && sActive && sWinOn && shift > 0 && sUiDy > 0;
        if (sSceneLatched == PORT_SCENE_DUNGEON)
            ok = ok && gDungeon != NULL;
        else if (sSceneLatched == PORT_SCENE_GROUND || sSceneLatched == PORT_SCENE_WORLDMAP || sSceneLatched == PORT_SCENE_FRIENDMAP)
            ok = ok && !sPictureMap && sContentH >= sHeight; /* else the box would land on black margins */
        else
            ok = 0;
        if (ok && ScanHud())
            PickHud();
        else
            sHud = sHudHold = 0;
        hud = sHud;
        /* in a dungeon the minimap (and the floor's title) is never a box */
        skip = (hud ? CELL_HUD : 0) | (sSceneLatched == PORT_SCENE_DUNGEON ? CELL_MAP : 0);
        if (!ok || !UiLines(ui, skip)) {
            sDockHad = sDockShift = sTopHad = sTopShift = 0;
            sDockMinTop = PORT_GBA_H;
            return;
        }
    }

    top = BottomBlock(ui, &lowest);
    /* the HUD moves up by sUiDy: its cells must stay above the lines the
     * docked bottom block shows (else the HUD stays and counts as UI) */
    if (hud && top < PORT_GBA_H && sHudMaxRow - sUiDy / 8 >= (top - 1) >> 3) {
        hud = sHud = sHudHold = 0;
        skip &= ~CELL_HUD;
        UiLines(ui, skip);
        top = BottomBlock(ui, &lowest);
    }
    if (mode & 4)
        end = TopBlock(ui, &first);

    sig = WindowSig();
    sigChanged = sig != sDockSig;
    sDockSig = sig;
    /* bottom: the highest line of the last DOCK_HOLD frames (a blinking
     * cursor that joins two boxes now and then must not make them jump) */
    if (top == PORT_GBA_H || !sDockHad || sigChanged) {
        sDockMinTop = top;
        sDockMinAge = 0;
    } else if (top <= sDockMinTop || ++sDockMinAge > DOCK_HOLD) {
        sDockMinTop = top;
        sDockMinAge = 0;
    } else {
        top = sDockMinTop;
    }
    /* top: the lowest end likewise */
    if (end == 0 || !sTopHad || sigChanged) {
        sTopMaxEnd = end;
        sTopMaxAge = 0;
    } else if (end >= sTopMaxEnd || ++sTopMaxAge > DOCK_HOLD) {
        sTopMaxEnd = end;
        sTopMaxAge = 0;
    } else {
        end = sTopMaxEnd;
    }
    /* the shifts: full for a block at an edge, none for a big menu (or
     * blocks that meet); a block crossing that limit glides */
    {
        int target = (mode & 1) && top >= DOCK_MIN_TOP && lowest >= DOCK_BOTTOM ? shift : 0;
        sDockShift = top == PORT_GBA_H ? 0 : Glide(sDockShift, target, sDockHad, sigChanged);
        sDockHad = top < PORT_GBA_H;
        if (sDockShift == 0)
            top = PORT_GBA_H;
        shift = sDockShift;

        target = end > 0 && first <= DOCK_TOP_START && end <= DOCK_TOP_END && end + DOCK_GAP <= top ? topShift : 0;
        sTopShift = end == 0 ? 0 : Glide(sTopShift, target, sTopHad, sigChanged);
        sTopHad = end > 0;
        if (sTopShift == 0 || end >= top)
            end = 0;
        topShift = sTopShift;
    }

    /* frame line -> GBA line of the UI layers */
    for (line = 0; line < sHeight; line++) {
        int v = line - sUiDy;
        if (end > 0 && line < end + sUiDy - topShift)
            v = line - sUiDy + topShift;
        else if (end > 0 && line < end + sUiDy)
            v = PORT_GBA_H + line - ((end + sUiDy - topShift) & ~7); /* empty rows (the HUD may pass there) */
        else if (v >= top)
            v = v - shift >= top ? v - shift : top - 1; /* the freed lines show the empty line above */
        virtuappu_mode1_ui_map[line] = (int16_t)v;
    }
    virtuappu_mode1_ui_map_active = end > 0 || top < PORT_GBA_H;

    if (hud) {
        MoveHud(sUiDx / 8, cols, virtuappu_mode1_ui_map, top < PORT_GBA_H ? top + sUiDy : sHeight);
        for (i = 0; i < 128; i++) {
            if (!HudSprite(i, CELL_HUD))
                continue;
            virtuappu_mode1_obj_dx[i] = (int16_t)(virtuappu_mode1_obj_dx[i] - (sUiDx & ~7));
            virtuappu_mode1_obj_dy[i] = (int16_t)(virtuappu_mode1_obj_dy[i] - sUiDy);
        }
        sDockEnd = sHudMaxRow + 1;
        sHudMoved = 1;
    }
    for (i = 0; i < 128; i++) {
        int x0, x1, y0, y1;
        if (!DockSprite(i) || (hud && HudSprite(i, CELL_HUD)) || !SlotRect(i, &x0, &x1, &y0, &y1))
            continue;
        if (top < PORT_GBA_H && y0 >= top && y0 < PORT_GBA_H)
            virtuappu_mode1_obj_dy[i] = (int16_t)(virtuappu_mode1_obj_dy[i] + shift);
        else if (end > 0 && y0 < end && y1 > first)
            virtuappu_mode1_obj_dy[i] = (int16_t)(virtuappu_mode1_obj_dy[i] - topShift);
    }
    sDockTop = top;
    sDockTopEnd = end;
}

/* The first frame row of the docked bottom block (message log, text box),
 * or the frame's height when there is none (port/port_overlay.c keeps the
 * HP bars off it). */
int Port_ViewBottomBlockTop(void)
{
    if (sDockTop >= PORT_GBA_H)
        return Port_ViewHeight();
    return sUiDy + sDockTop + sDockShift;
}

/* The dungeon status line in the frame, when the HUD shows at the frame's
 * top-left: its left/top and right edge (port/port_overlay.c puts the
 * partners' HP beside it). */
int Port_ViewHudStatus(int *x0, int *y0, int *x1)
{
    int dx = sUiDx - (sUiDx & ~7);
    if (!sHudMoved || !sStat)
        return 0;
    *x0 = sStatRect[0] + dx;
    *y0 = sStatRect[2];
    *x1 = sStatRect[1] + dx;
    return 1;
}

void Port_ViewOnVBlank(void)
{
    int w, h, cw, ch;
    int camX = 0, camY = 0, mapW = 0, mapH = 0, wrap = 0;

    /* the text boxes' window shape (WIN0H per line) the HBlank DMA armed
     * by the VBlank handler will show in the next frame */
    sWinOn = gDrawWindow && gWinBufferPtr != NULL;
    if (sWinOn) {
        int s;
        for (s = 0; s < PORT_GBA_H; s++)
            sWin0h[s] = (uint16_t)gWinBufferPtr[2 * s];
    }

    /* A scene stays current while its frame function keeps reporting;
     * after two frames without a report (title screen, menus) the frame
     * is a picture without a map again. */
    sSceneLatched = (Port_FrameCounter() - sSceneFrame <= 2) ? sScene : PORT_SCENE_NONE;
    SizeForMode(gPortViewMode, &w, &h);
    sActive = (w != PORT_GBA_W || h != PORT_GBA_H);
    sWidth = w;
    sHeight = h;

    /* The map's extent decides how much of the frame shows the world;
     * the rest of the frame stays black and the content is centred. */
    cw = PORT_GBA_W;
    ch = PORT_GBA_H;
    if (sActive) {
        switch (sSceneLatched) {
            case PORT_SCENE_DUNGEON:
                if (gDungeon != NULL) {
                    cw = w;
                    ch = h;
                }
                break;
            case PORT_SCENE_GROUND:
                if (GroundInfo(&camX, &camY, &mapW, &mapH, &wrap)) {
                    if (sPictureMap) {
                        cw = ClampToRoom(w, mapW, PORT_GBA_W);
                        ch = PORT_GBA_H;
                    } else if (wrap) {
                        cw = w;
                        ch = h;
                    } else if (mapW > PORT_GBA_W && mapH > PORT_GBA_H) {
                        /* a map made for the GBA screen in one direction
                         * (logos, fixed pictures) stays at the GBA size */
                        cw = ClampToRoom(w, mapW, PORT_GBA_W);
                        ch = ClampToRoom(h, mapH, PORT_GBA_H);
                    }
                }
                break;
            case PORT_SCENE_WORLDMAP:
            case PORT_SCENE_FRIENDMAP: {
                struct WorldMap *m = Port_WorldMap();
                if (sSceneLatched == PORT_SCENE_WORLDMAP && m != NULL) {
                    camX = m->bgPos.x;
                    camY = m->bgPos.y;
                } else if (sSceneLatched == PORT_SCENE_FRIENDMAP && gFriendAreasMapPtr != NULL) {
                    camX = gFriendAreasMapPtr->bgPos.x;
                    camY = gFriendAreasMapPtr->bgPos.y;
                } else {
                    break;
                }
                mapW = PICTURE_W;
                mapH = PICTURE_H;
                cw = ClampToRoom(w, mapW, PORT_GBA_W);
                ch = ClampToRoom(h, mapH, PORT_GBA_H);
                break;
            }
            default:
                break;
        }
    }
    sContentW = cw;
    sContentH = ch;
    if (!sActive) {
        sDx = sDy = 0;
    } else if (mapW > 0 && !wrap && cw > PORT_GBA_W) {
        /* the window follows the camera and stops at the map's edges */
        sDx = (w - cw) / 2 + WindowOffset(camX, PORT_GBA_W, cw, mapW);
        sDy = (h - ch) / 2 + WindowOffset(camY, PORT_GBA_H, ch, mapH);
    } else {
        sDx = (w - cw) / 2 + (cw - PORT_GBA_W) / 2;
        sDy = (h - ch) / 2 + (ch - PORT_GBA_H) / 2;
    }

    /* The logic frame that starts now checks visibility against the
     * content window. */
    gPortViewMarginLeft = sActive ? sDx - (w - cw) / 2 : 0;
    gPortViewMarginRight = sActive ? cw - PORT_GBA_W - gPortViewMarginLeft : 0;
    gPortViewMarginTop = sActive ? sDy - (h - ch) / 2 : 0;
    gPortViewMarginBottom = sActive ? ch - PORT_GBA_H - gPortViewMarginTop : 0;
}

/* ------------------------------------------------------- map layers */

static int FloorDiv(int v, int d)
{
    return v >= 0 ? v / d : -((d - 1 - v) / d);
}

/* The 3x3 tilemap entries of a dungeon cell, as the game chooses them
 * (dungeon_map_access.c, UpdateTrapsVisibility). */
static const u16 *DungeonCel(const Dungeon *dungeon, int cx, int cy)
{
    const Tile *tile = GetTile(cx, cy);
    if (tile->terrainFlags & TERRAIN_TYPE_UNK_x1000)
        return dungeon->unk12A18[26];
    if (tile->terrainFlags & TERRAIN_TYPE_SHOP)
        return dungeon->unk12A18[25];
    if (dungeon->unk181e8.hallucinating)
        return dungeon->unk11884[tile->unk8];
    if (tile->spawnOrVisibilityFlags.visibility & 4)
        return dungeon->unk12A18[27];
    if (tile->object != NULL) {
        Entity *obj = tile->object;
        if (GetEntityType(obj) == ENTITY_TRAP && (obj->isVisible || dungeon->unk181e8.showInvisibleTrapsMonsters)) {
            u8 trapType = GetEntInfo(obj)->flags;
            return dungeon->unk12A18[trapType];
        }
        return dungeon->unk11884[tile->unk8];
    }
    if (tile->terrainFlags & TERRAIN_TYPE_STAIRS)
        return dungeon->unk12A18[dungeon->unk3A12];
    return dungeon->unk11884[tile->unk8];
}

/* Fills the ring rows of BG3 for a dungeon window whose top-left is at
 * world pixel (x0, y0). */
static void FillDungeon(int bg, int x0, int y0, int cols)
{
    const Dungeon *dungeon = gDungeon;
    int tx0 = x0 >> 3, ty0 = y0 >> 3;
    int r, c;
    uint16_t *shadow = sShadow[bg];

    for (r = 0; r < 32; r++) {
        int ty = ty0 + r;
        int cy = FloorDiv(ty, 3), sy = ty - cy * 3;
        uint16_t *row = shadow + (ty & 31) * SHADOW_COLS;
        int lastCx = -100000;
        const u16 *cel = NULL;
        for (c = 0; c < cols; c++) {
            int tx = tx0 + c;
            int cx = FloorDiv(tx, 3), sx = tx - cx * 3;
            if (cx != lastCx) {
                cel = DungeonCel(dungeon, cx, cy);
                lastCx = cx;
            }
            row[c] = cel[sy * 3 + sx];
        }
    }
}

/* Fills the ring rows of one ground map layer. */
static void FillGround(int bg, const MapRender *mr, int layer, int x0, int y0, int cols)
{
    int dim = mr->chunkDimensions == CHUNK_DIMENSIONS_2x2 ? 2 : 3;
    int tx0 = x0 >> 3, ty0 = y0 >> 3;
    int widthTiles = mr->mapSizePixels.x / 8, heightTiles = mr->mapSizePixels.y / 8;
    const u16 *chunks = mr->chunkMappings[layer];
    const u16 *tiles = mr->tileMappings;
    uint16_t *shadow = sShadow[bg];
    int r, c;

    if (chunks == NULL || tiles == NULL || widthTiles <= 0 || heightTiles <= 0) {
        for (r = 0; r < 32 * SHADOW_COLS; r++)
            shadow[r] = BLANK_ENTRY;
        return;
    }
    /* The column part (wrap, clamp, chunk column) is the same for all 32
     * rows: computed once (the Vita's CPU has no divide instruction). */
    {
        int colChunk[SHADOW_COLS], colSub[SHADOW_COLS];
        uint8_t colBlank[SHADOW_COLS];
        for (c = 0; c < cols; c++) {
            int tx = tx0 + c, wx = tx, cx;
            if (mr->wrapAround) {
                wx %= widthTiles;
                if (wx < 0)
                    wx += widthTiles;
            }
            if (sPictureClamp && !mr->wrapAround) {
                /* the title screen (S02): its edge columns continue into
                 * the margins (sky and sea run on, the sea's reflection too) */
                if (wx < 0)
                    wx = 0;
                else if (wx >= widthTiles)
                    wx = widthTiles - 1;
            }
            cx = FloorDiv(wx, dim);
            colChunk[c] = cx;
            colSub[c] = wx - cx * dim;
            colBlank[c] = wx < 0 || wx >= widthTiles || cx >= mr->widthChunks || cx >= 64;
        }
        for (r = 0; r < 32; r++) {
            int ty = ty0 + r;
            uint16_t *row = shadow + (ty & 31) * SHADOW_COLS;
            int wy = ty;
            int cy, sy;
            if (mr->wrapAround) {
                wy %= heightTiles;
                if (wy < 0)
                    wy += heightTiles;
            }
            cy = FloorDiv(wy, dim);
            sy = wy - cy * dim;
            if (wy < 0 || wy >= heightTiles || cy >= mr->heightChunks ||
                (sPictureMap && (ty * 8 < mr->cameraPos.y || ty * 8 >= mr->cameraPos.y + PORT_GBA_H))) {
                for (c = 0; c < cols; c++)
                    row[c] = BLANK_ENTRY;
                continue;
            }
            {
                const u16 *chunkRow = chunks + cy * 64;
                const u16 *tileRow = tiles + sy * dim;
                for (c = 0; c < cols; c++)
                    row[c] = colBlank[c] ? BLANK_ENTRY : tileRow[chunkRow[colChunk[c]] * 9 + colSub[c]];
            }
        }
    }
}

/* A 64x64-tile picture kept in RAM (world map, friend areas map). */
static void FillPicture(int bg, const u16 (*map)[64], int x0, int y0, int cols)
{
    int tx0 = x0 >> 3, ty0 = y0 >> 3;
    uint16_t *shadow = sShadow[bg];
    int r, c;
    for (r = 0; r < 32; r++) {
        int ty = ty0 + r;
        uint16_t *row = shadow + (ty & 31) * SHADOW_COLS;
        for (c = 0; c < cols; c++) {
            int tx = tx0 + c;
            row[c] = (tx >= 0 && ty >= 0 && tx < PICTURE_W / 8 && ty < PICTURE_H / 8) ? map[ty][tx] : BLANK_ENTRY;
        }
    }
}

/* UI layer (BG0 / BG1): the VRAM tilemap inside the GBA screen rectangle,
 * `outside` beyond it. */
static void FillUi(int bg, uint16_t outside, int cols)
{
    const uint16_t *vram = (const uint16_t *)(gHostVram + 0x6000 + bg * 0x800);
    int hofs = IO16(0x10 + bg * 4) & 0x1FF, vofs = IO16(0x12 + bg * 4) & 0x1FF;
    int dx = bg < 2 ? sUiDx : sDx; /* text layers keep the frame's centre */
    int fine = (hofs - dx) & 7;
    uint16_t *shadow = sShadow[bg];
    int r, c;

    for (r = 0; r < 32; r++) {
        /* ring row r is VRAM tile row r; its top GBA line is 8r - vofs */
        uint16_t *row = shadow + r * SHADOW_COLS;
        int gy = ((8 * r - vofs) % 256 + 256) % 256;
        int rowVisible = gy < PORT_GBA_H || gy > 248;
        for (c = 0; c < cols; c++) {
            int gx = 8 * c - fine - dx; /* GBA x of the column's first pixel */
            int vcol = ((gx + hofs) >> 3) & 31;
            /* BG0 column 0 holds the game's black edge tile (0x279), a
             * mask for the GBA screen border: not part of the picture. */
            if (!rowVisible || gx <= -8 || gx >= PORT_GBA_W || (bg == 0 && hofs == 0 && vcol == 0))
                row[c] = outside;
            else
                row[c] = vram[r * 32 + vcol];
        }
    }
}

static void ShadowSet(int bg, int on)
{
    virtuappu_mode1_ws_shadow[bg] = on ? sShadow[bg] : NULL;
    virtuappu_mode1_ws_shadow_cols[bg] = (uint8_t)SHADOW_COLS;
    virtuappu_mode1_ws_shadow_stride[bg] = (uint8_t)SHADOW_COLS;
    virtuappu_mode1_ws_shadow_base_tile[bg] = 0;
}

/* Sets the renderer's scroll of `bg` so that the window's left/top is at
 * world pixel (x0, y0): the game's register plus the port's shift. */
static void WorldScroll(int bg, int x0, int y0)
{
    int hofs = IO16(0x10 + bg * 4) & 0x1FF;
    int vofs = IO16(0x12 + bg * 4) & 0x1FF;
    virtuappu_mode1_bg_dx[bg] = ((x0 - hofs) & 0x1FF);
    virtuappu_mode1_bg_dy[bg] = ((y0 - vofs) & 0x1FF);
}

static void DumpState(void)
{
#ifndef __vita__
    static int dumpFrame = -2;
    int i;
    if (dumpFrame == -2) {
        const char *e = getenv("PMD_VIEW_DUMP");
        dumpFrame = e ? atoi(e) : -1;
    }
    if ((int)Port_FrameCounter() != dumpFrame)
        return;
    Platform_Log("view: scene=%d size=%dx%d content=%dx%d dx=%d dy=%d\n", sSceneLatched, sWidth, sHeight, sContentW, sContentH, sDx, sDy);
    for (i = 0; i < 128; i++) {
        u16 a0 = *(u16 *)(gHostOam + i * 8), a1 = *(u16 *)(gHostOam + i * 8 + 2);
        if ((a0 & 0x300) == 0x200)
            continue;
        Platform_Log("oam %3d y=%3d x=%3d base=%d,%d a0=%04x a1=%04x staged=%d\n", i, a0 & 0xFF, a1 & 0x1FF, sSlotX[i], sSlotY[i], a0, a1, virtuappu_mode1_obj_staged[i]);
    }
#endif
}

/* Called right before a frame is rendered. */
/* Scenes without a map (title, menus): the game's tilemaps hold rows
 * beyond the 160 GBA lines (scroll effects such as the title screen's
 * sea), which must not show above or below the GBA picture. */
/* Columns outside the picture of a scene without a map, which is
 * narrower than the frame: [left, right) keeps its pixels; left = 0 and
 * right = width when nothing is to be blanked. */
void Port_ViewBlankCols(int *left, int *right)
{
    *left = 0;
    *right = sWidth;
    if (!sActive || sContentW >= sWidth)
        return;
    if (sSceneLatched == PORT_SCENE_GROUND && !sPictureMap)
        return; /* a map narrower than the frame: its edge is drawn as is */
    if (sPictureClamp)
        return; /* the title runs on into the margins */
    *left = (sWidth - sContentW) / 2;
    *right = *left + sContentW;
}

void Port_ViewBlankRows(int *top, int *bottom)
{
#ifndef __vita__
    if (getenv("PMD_DARK_DEBUG") && Port_FrameCounter() % 300 == 0)
    {
        uint16_t d1, d2, d3, dispstat;
        memcpy(&d1, gHostIo + 0x0C6, 2); memcpy(&d2, gHostIo + 0x0D2, 2); memcpy(&d3, gHostIo + 0x0DE, 2); memcpy(&dispstat, gHostIo + 4, 2);
        if (gGroundMapDungeon_3001B70 != NULL) {
            const MapRender *mr = &gGroundMapDungeon_3001B70->mapRender[0];
            Platform_Log("blank: dispcnt %04x map %dx%d chunks %dx%d dim %d wrap %d cam %d,%d ctx %d bgs %d first %d\n", IO16(0),
                         mr->mapSizePixels.x, mr->mapSizePixels.y, mr->widthChunks, mr->heightChunks, mr->chunkDimensions, mr->wrapAround,
                         mr->cameraPos.x, mr->cameraPos.y, gGroundMapDungeon_3001B70->unk474, mr->numBgs, mr->unk2);
        }
        Platform_Log("blank: active %d scene %d content %dx%d dx %d dy %d dma %04x %04x %04x dispstat %04x bpc %s\n", sActive, sSceneLatched, sContentW, sContentH, sDx, sDy, d1, d2, d3, dispstat,
                     (gGroundMapDungeon_3001B70 && gGroundMapDungeon_3001B70->bpcFile && gGroundMapDungeon_3001B70->bpcFile->file) ? (const char *)gGroundMapDungeon_3001B70->bpcFile->file->name : "-");
    }
#endif
    /* a scene without a map keeps the frame as content (the picture is
     * centred, the renderer wraps the tilemaps outside): only the 160 GBA
     * rows may show */
    if (!sActive) {
        *top = 0;
        *bottom = 0;
        return;
    }
    /* per-line effects (HBlank DMA: the title screen's sea) exist for the
     * 160 GBA lines only: the rows outside would show the map without them */
    if (sSceneLatched != PORT_SCENE_NONE && sContentH > PORT_GBA_H && !HBlankDmaActive()) {
        *top = 0;
        *bottom = 0;
        return;
    }
    *top = sDy;
    *bottom = sDy + PORT_GBA_H;
}

void Port_ViewBeforeRender(int *width, int *height)
{
    int i, cols;

    virtuappu_mode1_ws_full_view = 0;
    for (i = 0; i < 4; i++)
        ShadowSet(i, 0);
    if (!sActive) {
        virtuappu_mode1_obj_port = 0;
        virtuappu_mode1_win_dx = virtuappu_mode1_win_dy = 0;
        virtuappu_mode1_line_dy = 0;
        virtuappu_mode1_ui_map_active = 0;
        sHudMoved = 0;
        for (i = 0; i < 4; i++)
            virtuappu_mode1_bg_dx[i] = virtuappu_mode1_bg_dy[i] = 0;
        *width = PORT_GBA_W;
        *height = PORT_GBA_H;
        return;
    }

    cols = sWidth / 8 + 2;
    if (cols > SHADOW_COLS)
        cols = SHADOW_COLS;
    virtuappu_mode1_ws_full_view = 1;

    /* UI layers (text, boxes, menus) at the GBA screen's place in the
     * frame's centre, whatever the world window does at a map's edge */
    sUiDx = (sWidth - PORT_GBA_W) / 2;
    sUiDy = (sHeight - PORT_GBA_H) / 2;
    for (i = 0; i < 2; i++) {
        virtuappu_mode1_bg_dx[i] = (-sUiDx) & 0x1FF;
        virtuappu_mode1_bg_dy[i] = (-sUiDy) & 0x1FF;
    }
    FillUi(0, BLANK_ENTRY, cols);
    /* BG1 carries the darkness: the game hides it inside its window. A
     * window over the whole GBA screen (a lit floor, a ground scene) means
     * nothing is dark, so the margins get no dark tile either. */
    FillUi(1, DarknessActive() ? DARK_ENTRY : BLANK_ENTRY, cols);
    ShadowSet(0, 1);
    ShadowSet(1, 1);

    if (sContentW == PORT_GBA_W && sContentH == PORT_GBA_H) {
        /* no map around the GBA screen: the whole picture is UI */
        for (i = 2; i < 4; i++) {
            virtuappu_mode1_bg_dx[i] = (-sDx) & 0x1FF;
            virtuappu_mode1_bg_dy[i] = (-sDy) & 0x1FF;
            FillUi(i, BLANK_ENTRY, cols);
            ShadowSet(i, 1);
        }
    } else if (sSceneLatched == PORT_SCENE_DUNGEON && gDungeon != NULL) {
        const Dungeon *dungeon = gDungeon;
        int x0 = dungeon->unk181e8.cameraPixelPos.x - sDx;
        int y0 = dungeon->unk181e8.cameraPixelPos.y - (int)dungeon->unk181e8.unk181FC - sDy;
        FillDungeon(3, x0, y0, cols);
        ShadowSet(3, 1);
        WorldScroll(3, x0, y0);
        /* BG2: grid / effects made for the GBA screen: no shift, clipped
         * to the GBA rectangle by showing it as a UI layer */
        FillUi(2, BLANK_ENTRY, cols);
        ShadowSet(2, 1);
        virtuappu_mode1_bg_dx[2] = (-sDx) & 0x1FF;
        virtuappu_mode1_bg_dy[2] = (-sDy) & 0x1FF;
    } else if (sSceneLatched == PORT_SCENE_WORLDMAP || sSceneLatched == PORT_SCENE_FRIENDMAP) {
        const u16 (*bg2)[64], (*bg3)[64];
        int x0, y0;
        if (sSceneLatched == PORT_SCENE_WORLDMAP) {
            struct WorldMap *m = Port_WorldMap();
            bg2 = m->unk3114;
            bg3 = m->unk1114;
            x0 = m->bgPos.x - sDx;
            y0 = m->bgPos.y - sDy;
        } else {
            bg2 = gFriendAreasMapPtr->unk2014;
            bg3 = gFriendAreasMapPtr->unk14;
            x0 = gFriendAreasMapPtr->bgPos.x - sDx;
            y0 = gFriendAreasMapPtr->bgPos.y - sDy;
        }
        FillPicture(2, bg2, x0, y0, cols);
        FillPicture(3, bg3, x0, y0, cols);
        ShadowSet(2, 1);
        ShadowSet(3, 1);
        WorldScroll(2, x0, y0);
        WorldScroll(3, x0, y0);
    } else if (sSceneLatched == PORT_SCENE_GROUND && gGroundMapDungeon_3001B70 != NULL) {
        GroundBg *g = gGroundMapDungeon_3001B70;
        int ctx, k, bg2Done = 0;
        for (ctx = 0; ctx < g->unk474; ctx++) {
            const MapRender *mr = &g->mapRender[ctx];
            for (k = 0; k < mr->numBgs; k++) {
                int layer = mr->unk2 + k;
                int bg = 2 + g->unk52C.unkA + layer;
                int x0, y0;
                if (bg < 2 || bg > 3)
                    continue;
                x0 = mr->cameraPos.x - sDx;
                y0 = mr->cameraPos.y - sDy;
#ifndef __vita__
                if (getenv("PMD_GROUND_DEBUG") && Port_FrameCounter() % 200 == 0)
                    Platform_Log("ground: ctx %d k %d layer %d bg %d map %dx%d chunks %dx%d wrap %d cam %d,%d clamp %d hofs %d\n", ctx, k, layer, bg,
                                 mr->mapSizePixels.x, mr->mapSizePixels.y, mr->widthChunks, mr->heightChunks, mr->wrapAround, mr->cameraPos.x,
                                 mr->cameraPos.y, sPictureClamp, IO16(0x10 + bg * 4) & 0x1FF);
#endif
                FillGround(bg, mr, k, x0, y0, cols);
                ShadowSet(bg, 1);
                WorldScroll(bg, x0, y0);
                if (bg == 2)
                    bg2Done = 1;
            }
        }
        /* the weather (cloud shadows) is a second ground map with its own
         * camera, drawn by the game for the GBA screen only */
        if (!bg2Done && gUnknown_3001B78 != NULL) {
            GroundBg *wg = gUnknown_3001B78;
            for (ctx = 0; ctx < wg->unk474; ctx++) {
                const MapRender *mr = &wg->mapRender[ctx];
                for (k = 0; k < mr->numBgs; k++) {
                    int layer = mr->unk2 + k;
                    int bg = 2 + wg->unk52C.unkA + layer;
                    int x0, y0;
                    if (bg != 2)
                        continue;
                    x0 = mr->cameraPos.x - sDx;
                    y0 = mr->cameraPos.y - sDy;
                    FillGround(bg, mr, k, x0, y0, cols);
                    ShadowSet(bg, 1);
                    WorldScroll(bg, x0, y0);
                    bg2Done = 1;
                }
            }
        }
        if (!bg2Done) {
            /* other BG2 use: the VRAM tilemap, moved with the world */
            virtuappu_mode1_bg_dx[2] = (-sDx) & 0x1FF;
            virtuappu_mode1_bg_dy[2] = (-sDy) & 0x1FF;
        }
    }

    /* the windows (WIN0H/WIN1H per line by HBlank DMA) shape the game's
     * text boxes and the dungeon's darkness: screen UI, anchored like BG0/1
     * (with the world's offset a text box at the camera's lower stop lost
     * its fill in the top rows) */
    virtuappu_mode1_win_dx = sUiDx;
    virtuappu_mode1_win_dy = sUiDy;
    virtuappu_mode1_line_dy = sUiDy;
    virtuappu_mode1_obj_port = 1;
    for (i = 0; i < 128; i++) {
        virtuappu_mode1_obj_dx[i] = (int16_t)(sSlotUi[i] ? sUiDx : sDx);
        virtuappu_mode1_obj_dy[i] = (int16_t)(sSlotUi[i] ? sUiDy : sDy);
        virtuappu_mode1_obj_base_x[i] = sSlotX[i];
        virtuappu_mode1_obj_base_y[i] = sSlotY[i];
        /* a slot the game's sprite system did not fill this frame (or the
         * one before) keeps GBA rules: parked below line 160 = hidden */
        virtuappu_mode1_obj_staged[i] = sSlotFrame[i] + 2 > Port_FrameCounter() + 1 && sSlotFrame[i] != 0;
#ifndef __vita__
        /* PMD_UIOFF_LOG=1: screen UI sprites outside the GBA screen */
        if (getenv("PMD_UIOFF_LOG") && virtuappu_mode1_obj_staged[i] && sSlotUi[i] && sActive && UiSpriteOffScreen(i)) {
            uint16_t q[3];
            memcpy(q, gHostOam + i * 8, 6);
            Platform_Log("uioff %u scene %d slot %d base %d,%d oam %04x %04x %04x\n", Port_FrameCounter(), sSceneLatched, i, sSlotX[i], sSlotY[i], q[0], q[1], q[2]);
        }
#endif
        if (virtuappu_mode1_obj_staged[i] && sSlotUi[i] && sActive && !sPictureClamp &&
            sSceneLatched != PORT_SCENE_DUNGEON && UiSpriteOffScreen(i))
            virtuappu_mode1_obj_dy[i] = 0x3000; /* far below the frame: not drawn */
    }
    /* the title's sea row continued to the frame's edges (copies into free
     * OAM slots, undone by Port_ViewAfterRender) */
    if (sPictureClamp)
        ExtendSpriteRows();
    Dock();
#ifndef __vita__
    if (getenv("PMD_DOCK_LOG")) {
        static int lastTop = -1, lastEnd = -1;
        if (sDockTop != lastTop || sDockEnd + 1000 * sDockTopEnd != lastEnd)
            Platform_Log("dock %u: scene %d bottom block from %d (shift %d), top block to %d (shift %d), hud rows %d\n", Port_FrameCounter(), sSceneLatched, sDockTop, sDockShift, sDockTopEnd, sTopShift, sDockEnd);
        lastTop = sDockTop;
        lastEnd = sDockEnd + 1000 * sDockTopEnd;
    }
#endif
    DumpState();
#ifndef __vita__
    {
        static int viewLog = -1;
        static char last[160];
        char line[160];
        if (viewLog < 0)
            viewLog = getenv("PMD_VIEW_LOG") != NULL;
        if (viewLog) {
            snprintf(line, sizeof(line), "scene %d content %dx%d dx %d dy %d picture %d map %s", sSceneLatched, sContentW, sContentH, sDx, sDy, sPictureMap,
                     (gGroundMapDungeon_3001B70 && gGroundMapDungeon_3001B70->bpcFile && gGroundMapDungeon_3001B70->bpcFile->file) ? (const char *)gGroundMapDungeon_3001B70->bpcFile->file->name : "-");
            if (strcmp(line, last) != 0) {
                Platform_Log("view %u: %s\n", Port_FrameCounter(), line);
                strncpy(last, line, sizeof(last) - 1);
            }
        }
    }
#endif
    *width = sWidth;
    *height = sHeight;
}
