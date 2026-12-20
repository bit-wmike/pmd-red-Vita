/*
 * Port overlay: HP bars over enemy monsters in dungeons and the partners'
 * HP beside the status line.
 *
 * The frame loop calls Port_OverlayOnVBlank() right after the game's VBlank
 * handler - the OAM and view shift written then are what the next rendered
 * frame shows - and Port_OverlayDraw() after the PPU has rendered the frame,
 * before it is handed to the platform. Drawing writes a few dozen pixels per
 * bar straight into the ABGR8888 frame; nothing is allocated.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "port/port.h"
#include "port/port_view.h"
#include "port/port_config.h"
#include "port/port_overlay.h"
#include "port/port_panel.h"

#include "global.h"
#include "run_dungeon.h"
#include "dungeon_util.h"
#include "structs/str_dungeon.h"
#include "structs/dungeon_entity.h"
#include "pokemon.h"

#define ABGR(r, g, b) (0xFF000000u | ((uint32_t)(b) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(r))

/* ---- HP bars ---------------------------------------------------------- */

#define BAR_W 16 /* inner width (pixels of fill at full HP) */
#define BAR_H 3
#define BAR_BELOW 8  /* rows below the monster's centre: under the feet, clear of the
                     * damage numbers and emotes that rise above the head */

struct Bar {
    short x, y; /* frame position of the bar's top-left inner pixel */
    short cx, cy; /* the monster's centre in the frame */
    unsigned char fill; /* 0..BAR_W */
    unsigned char level; /* 0 green, 1 yellow, 2 red */
};

static struct Bar sBars[DUNGEON_MAX_WILD_POKEMON];
static int sBarCount;

static int BarWanted(Entity *ent)
{
    EntityInfo *info;
    if (ent == NULL || ent->type != ENTITY_MONSTER || !ent->isVisible)
        return 0;
    info = GetEntInfo(ent);
    if (!info->isNotTeamMember)
        return 0;
    /* a shopkeeper minding its shop is not an enemy */
    if (info->shopkeeper == SHOPKEEPER_MODE_SHOPKEEPER)
        return 0;
    /* darkness, invisibility: the same rule as the sprite */
    return Port_ShouldDrawEntity(ent) != 0;
}

static void CollectBars(void)
{
    const Dungeon *d = gDungeon;
    int dx, dy, i;

    sBarCount = 0;
    if (gPortConfig.hpBars == 0 || d == NULL || Port_ViewSceneShown() != PORT_SCENE_DUNGEON)
        return;
    Port_ViewWorldShift(&dx, &dy);
    for (i = 0; i < DUNGEON_MAX_WILD_POKEMON; i++) {
        Entity *ent = d->wildPokemon[i];
        EntityInfo *info;
        struct Bar *b;
        int hp, max, x, y;

        if (!BarWanted(ent))
            continue;
        info = GetEntInfo(ent);
        hp = info->HP;
        max = info->maxHPStat;
        if (max <= 0 || hp <= 0) /* defeated: no bar during the faint animation */
            continue;
        if (hp > max)
            hp = max;
        x = (ent->pixelPos.x / 256) - d->unk181e8.cameraPixelPos.x + dx;
        y = ((ent->pixelPos.y - ent->elevation) / 256) - d->unk181e8.cameraPixelPos.y + dy;
        b = &sBars[sBarCount++];
        b->x = (short)(x - BAR_W / 2);
        b->y = (short)(y + BAR_BELOW);
        b->cx = (short)x;
        b->cy = (short)y;
        b->fill = (unsigned char)((hp * BAR_W + max / 2) / max);
        if (hp > 0 && b->fill == 0)
            b->fill = 1;
        b->level = (hp * 4 < max) ? 2 : (hp * 2 < max) ? 1 : 0;
    }
}

static void PutPixel(uint32_t *frame, int width, int height, int pitch, int x, int y, uint32_t color)
{
    if (x >= 0 && y >= 0 && x < width && y < height)
        frame[y * pitch + x] = color;
}

static void FillRect(uint32_t *frame, int width, int height, int pitch, int x, int y, int w, int h, uint32_t color)
{
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + w > width ? width : x + w, y1 = y + h > height ? height : y + h;
    int r, c;
    for (r = y0; r < y1; r++) {
        uint32_t *row = frame + r * pitch;
        for (c = x0; c < x1; c++)
            row[c] = color;
    }
}

int Port_ViewBottomBlockTop(void); /* port/port_view.c */

/* The rendered frame is black around the monster: a fade to black (floor
 * change) - the bar would hang alone on the black screen. */
static int FadedOut(const uint32_t *frame, int width, int height, int pitch, int x, int y)
{
    static const signed char pts[3][2] = {{0, -4}, {-3, 0}, {3, 0}};
    int k;
    for (k = 0; k < 3; k++) {
        int px = x + pts[k][0], py = y + pts[k][1];
        if (px < 0 || py < 0 || px >= width || py >= height)
            continue;
        if ((frame[py * pitch + px] & 0x00FFFFFFu) != 0)
            return 0;
    }
    return 1;
}

static void DrawBars(uint32_t *frame, int width, int height, int pitch)
{
    int blockTop = Port_ViewBottomBlockTop();
    static const uint32_t fillColor[3] = {ABGR(0x40, 0xD8, 0x40), ABGR(0xF0, 0xD0, 0x20), ABGR(0xF0, 0x30, 0x30)};
    const uint32_t outline = ABGR(0x10, 0x10, 0x10), empty = ABGR(0x38, 0x38, 0x38);
    int i;
    for (i = 0; i < sBarCount; i++) {
        const struct Bar *b = &sBars[i];
        /* not over the message log / a text box (the monster is under it),
         * not on a faded-out screen */
        if (b->y + BAR_H + 1 >= blockTop || FadedOut(frame, width, height, pitch, b->cx, b->cy))
            continue;
        FillRect(frame, width, height, pitch, b->x - 1, b->y - 1, BAR_W + 2, BAR_H + 2, outline);
        FillRect(frame, width, height, pitch, b->x, b->y, BAR_W, BAR_H, empty);
        if (b->fill > 0)
            FillRect(frame, width, height, pitch, b->x, b->y, b->fill, BAR_H, fillColor[b->level]);
    }
}

/* ---- partners' HP beside the status line ------------------------------ */

/* Drawn with the game's own HUD font, the tiles the status line uses: the
 * plain capitals at 0x258 + ASCII, the HUD digits 0x2BF + n and "/" 0x2BD
 * (palette 15, BG0 character base 0). */
#define HUD_TILE_CAPITAL(c) (0x258 + (c))
#define HUD_TILE_DIGIT(n) (0x2BF + (n))
#define HUD_TILE_SLASH 0x2BD
#define HUD_PALETTE 15

static uint32_t Rgb555(uint16_t c)
{
    unsigned r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    return ABGR((r << 3) | (r >> 2), (g << 3) | (g >> 2), (b << 3) | (b >> 2));
}

/* One 8x8 4bpp tile of BG0 at (x, y); colour 0 is transparent. */
static void DrawHudTile(uint32_t *frame, int width, int height, int pitch, int x, int y, int tile)
{
    const uint8_t *t = (const uint8_t *)VRAM + tile * 32;
    const uint16_t *pal = (const uint16_t *)PLTT + HUD_PALETTE * 16;
    int row, col;
    for (row = 0; row < 8; row++) {
        for (col = 0; col < 8; col++) {
            unsigned idx = (t[row * 4 + col / 2] >> ((col & 1) * 4)) & 15;
            if (idx != 0)
                PutPixel(frame, width, height, pitch, x + col, y + row, Rgb555(pal[idx]));
        }
    }
}

#define MAX_PARTNERS 3
struct Partner {
    unsigned char name[12]; /* the game's Latin-1 name */
    short hp, max;
};
static struct Partner sPartners[MAX_PARTNERS];
static int sPartnerCount;

static void CollectPartners(void)
{
    const Dungeon *d = gDungeon;
    int i;

    sPartnerCount = 0;
    if (gPortConfig.hpBars == 0 || d == NULL || Port_ViewSceneShown() != PORT_SCENE_DUNGEON)
        return;
    for (i = 0; i < MAX_TEAM_MEMBERS && sPartnerCount < MAX_PARTNERS; i++) {
        Entity *ent = d->teamPokemon[i];
        EntityInfo *info;
        struct Partner *p;
        if (ent == NULL || !EntityIsValid(ent))
            continue;
        info = GetEntInfo(ent);
        if (info->isTeamLeader || info->isNotTeamMember)
            continue;
        p = &sPartners[sPartnerCount++];
        memset(p->name, 0, sizeof(p->name));
        if (gRecruitedPokemonRef != NULL && info->teamIndex < MAX_TEAM_MEMBERS)
            memcpy(p->name, gRecruitedPokemonRef->dungeonTeam[info->teamIndex].name, POKEMON_NAME_LENGTH);
        p->hp = info->HP < 0 ? 0 : info->HP;
        p->max = info->maxHPStat;
    }
}

/* A Latin-1 letter as a capital A-Z (0 = none); *dots for an umlaut. */
static int Capital(unsigned char c, int *dots)
{
    *dots = 0;
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 'A';
    if (c >= 'A' && c <= 'Z')
        return c;
    switch (c) {
        case 0xC4: case 0xE4: *dots = 1; return 'A';
        case 0xD6: case 0xF6: *dots = 1; return 'O';
        case 0xDC: case 0xFC: *dots = 1; return 'U';
        case 0xDF: return 'S';
        case 0xC0: case 0xC1: case 0xC2: case 0xE0: case 0xE1: case 0xE2: return 'A';
        case 0xC8: case 0xC9: case 0xCA: case 0xE8: case 0xE9: case 0xEA: return 'E';
        case 0xCC: case 0xCD: case 0xCE: case 0xEC: case 0xED: case 0xEE: return 'I';
        case 0xD2: case 0xD3: case 0xD4: case 0xF2: case 0xF3: case 0xF4: return 'O';
        case 0xD9: case 0xDA: case 0xDB: case 0xF9: case 0xFA: case 0xFB: return 'U';
        case 0xC7: case 0xE7: return 'C';
        case 0xD1: case 0xF1: return 'N';
    }
    return 0;
}

int Port_ViewHudStatus(int *x0, int *y0, int *x1); /* port/port_view.c */

#define PARTNER_BAR_W 24
#define NAME_MAX 8 /* tiles; longer names are cut */

/* "NAME 22/30" and a bar per partner, in a row right of the status line
 * (a second row below when the screen is too narrow). */
static void DrawPartners(uint32_t *frame, int width, int height, int pitch)
{
    static const uint32_t fillColor[3] = {ABGR(0x40, 0xD8, 0x40), ABGR(0xF0, 0xD0, 0x20), ABGR(0xF0, 0x30, 0x30)};
    const uint32_t outline = ABGR(0x10, 0x10, 0x10), empty = ABGR(0x38, 0x38, 0x38);
    int sx0, sy0, sx1, x, y, i;

    if (!Port_ViewHudStatus(&sx0, &sy0, &sx1))
        return;
    x = sx1 + 8;
    y = sy0;
    for (i = 0; i < sPartnerCount; i++) {
        const struct Partner *p = &sPartners[i];
        char num[16];
        int n, k, w, fill, level, hp = p->hp > p->max ? p->max : p->hp, letters[NAME_MAX];
        snprintf(num, sizeof(num), "%d/%d", hp, p->max);
        for (n = 0, k = 0; k < POKEMON_NAME_LENGTH && p->name[k] && n < NAME_MAX; k++) {
            int dots, c = Capital(p->name[k], &dots);
            if (c != 0)
                letters[n++] = c;
        }
        w = 8 * n + 4 + 8 * (int)strlen(num) + 4 + PARTNER_BAR_W + 2;
        if (x + w > width - 4 && x > sx1 + 8) {
            x = sx1 + 8;
            y += 10;
        }
        for (k = 0; k < n; k++, x += 8)
            DrawHudTile(frame, width, height, pitch, x, y, HUD_TILE_CAPITAL(letters[k]));
        x += 4;
        for (k = 0; num[k]; k++, x += 8)
            DrawHudTile(frame, width, height, pitch, x, y, num[k] == '/' ? HUD_TILE_SLASH : HUD_TILE_DIGIT(num[k] - '0'));
        x += 4;
        fill = p->max > 0 ? (hp * PARTNER_BAR_W + p->max / 2) / p->max : 0;
        if (hp > 0 && fill == 0)
            fill = 1;
        level = (hp * 4 < p->max) ? 2 : (hp * 2 < p->max) ? 1 : 0;
        FillRect(frame, width, height, pitch, x - 1, y + 1, PARTNER_BAR_W + 2, 6, outline);
        FillRect(frame, width, height, pitch, x, y + 2, PARTNER_BAR_W, 4, empty);
        if (fill > 0)
            FillRect(frame, width, height, pitch, x, y + 2, fill, 4, fillColor[level]);
        x += PARTNER_BAR_W + 12;
    }
}

/* ---- hooks ------------------------------------------------------------ */

void Port_OverlayOnVBlank(void)
{
    CollectBars();
    CollectPartners();
}

void Port_OverlayDraw(uint32_t *frame, int width, int height, int pitch)
{
    if (sBarCount > 0 && gPortConfig.hpBars != 0)
        DrawBars(frame, width, height, pitch);
    if (sPartnerCount > 0 && gPortConfig.hpBars != 0)
        DrawPartners(frame, width, height, pitch);
}
