/* 1-bit raster and the pet's pixel art. See pet_gfx.h. */
#include "pet_gfx.h"

#include <string.h>

/* ------------------------------------------------------------------ raster */

void gfx_clear(gfx_t *g, int c) { memset(g->bits, c ? 0xFF : 0x00, (size_t)g->stride * g->h); }

void gfx_px(gfx_t *g, int x, int y, int c)
{
    if (x < 0 || y < 0 || x >= g->w || y >= g->h) return;
    uint8_t *b = &g->bits[y * g->stride + (x >> 3)];
    uint8_t m = (uint8_t)(0x80 >> (x & 7));
    if (c) *b |= m;
    else *b &= (uint8_t)~m;
}

int gfx_get(const gfx_t *g, int x, int y)
{
    if (x < 0 || y < 0 || x >= g->w || y >= g->h) return 0;
    return (g->bits[y * g->stride + (x >> 3)] >> (7 - (x & 7))) & 1;
}

void gfx_hline(gfx_t *g, int x0, int x1, int y, int c)
{
    if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
    for (int x = x0; x <= x1; x++) gfx_px(g, x, y, c);
}

void gfx_vline(gfx_t *g, int x, int y0, int y1, int c)
{
    if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
    for (int y = y0; y <= y1; y++) gfx_px(g, x, y, c);
}

void gfx_line(gfx_t *g, int x0, int y0, int x1, int y1, int c)
{
    int dx = x1 > x0 ? x1 - x0 : x0 - x1, sx = x0 < x1 ? 1 : -1;
    int dy = y1 > y0 ? y0 - y1 : y1 - y0, sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        gfx_px(g, x0, y0, c);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

void gfx_rect(gfx_t *g, int x, int y, int w, int h, int c)
{
    for (int j = y; j < y + h; j++) gfx_hline(g, x, x + w - 1, j, c);
}

void gfx_frame(gfx_t *g, int x, int y, int w, int h, int t, int c)
{
    gfx_rect(g, x, y, w, t, c);
    gfx_rect(g, x, y + h - t, w, t, c);
    gfx_rect(g, x, y, t, h, c);
    gfx_rect(g, x + w - t, y, t, h, c);
}

void gfx_ellipse_fill(gfx_t *g, int cx, int cy, int rx, int ry, int c)
{
    if (rx <= 0 || ry <= 0) return;
    long rx2 = (long)rx * rx, ry2 = (long)ry * ry;
    for (int y = -ry; y <= ry; y++) {
        /* widest x with x^2/rx^2 + y^2/ry^2 <= 1 (sampled at pixel centres) */
        long lim = rx2 * ry2 - (long)y * y * rx2;
        int x = rx;
        while (x > 0 && (long)x * x * ry2 > lim) x--;
        if ((long)x * x * ry2 <= lim) gfx_hline(g, cx - x, cx + x, cy + y, c);
    }
}

void gfx_blob(gfx_t *g, int cx, int cy, int rx, int ry, int t)
{
    gfx_ellipse_fill(g, cx, cy, rx, ry, GFX_BLACK);
    gfx_ellipse_fill(g, cx, cy, rx - t, ry - t, GFX_WHITE);
}

void gfx_dither(gfx_t *g, int x, int y, int w, int h)
{
    for (int j = y; j < y + h; j++)
        for (int i = x; i < x + w; i++)
            if (((i + j) & 1) == 0) gfx_px(g, i, j, GFX_BLACK);
}

int gfx_sprite_w(const char *const *rows) { return rows[0] ? (int)strlen(rows[0]) : 0; }

int gfx_sprite_h(const char *const *rows)
{
    int h = 0;
    while (rows[h]) h++;
    return h;
}

void gfx_sprite(gfx_t *g, const char *const *rows, int x, int y, int scale, bool mirror)
{
    int w = gfx_sprite_w(rows);
    for (int j = 0; rows[j]; j++) {
        for (int i = 0; rows[j][i]; i++) {
            char ch = rows[j][mirror ? w - 1 - i : i];
            if (ch != '#' && ch != '.') continue;
            gfx_rect(g, x + i * scale, y + j * scale, scale, scale, ch == '#');
        }
    }
}

/* ------------------------------------------------------------------ art */

#define S(...) ((const char *const[]){__VA_ARGS__, NULL})

static const char *const EYE_DOT[] = {" #### ", "##..##", "#..###", "######", "######", " #### ", NULL};
static const char *const EYE_HAPPY[] = {"  ###  ", " ##.## ", "##   ##", "#     #", NULL};
static const char *const EYE_CLOSED[] = {"#     #", "##   ##", " ##### ", NULL};
static const char *const EYE_DROOPY[] = {"#######", "#######", "#.###.#", " ##### ", NULL};
static const char *const EYE_STRAIN[] = {"##    ", " ###  ", "  ### ", " ###  ", "##    ", NULL};
static const char *const EYE_BIG[] = {"  ###  ", " #...# ", "#.....#", "#..##.#", "#..##.#", " #...# ", "  ###  ", NULL};

static const char *const EYE_ANGRY_L[] = {"##     ", "####   ", " ######", " ##..##", " ######", "  #### ", NULL};
static const char *const EYE_HEART[] = {" ## ## ", "#######", "#######", " ##### ", "  ###  ", "   #   ", NULL};
static const char *const EYE_UP[] = {" #### ", "#..###", "#..###", "######", " #### ", NULL};
static const char *const SHADES[] = {
    "###########################",
    " ###########   ########### ",
    " ##..#######   ##..####### ",
    " ###..######   ###..###### ",
    "  #########     #########  ",
    "   #######       #######   ", NULL};

static const char *const MOUTH_SMILE[] = {"#       #", "##     ##", " ####### ", NULL};
static const char *const MOUTH_GRIN[] = {"###########", "#.........#", " #.......# ", "  ##...##  ", "    ###    ", NULL};
static const char *const MOUTH_FROWN[] = {"  #####  ", " ##   ## ", "##     ##", NULL};
static const char *const MOUTH_O[] = {" ### ", "#...#", "#...#", "#...#", " ### ", NULL};
static const char *const MOUTH_WIDE[] = {" ######### ", "#.........#", "#.........#", "#...###...#", " ######### ", NULL};
static const char *const MOUTH_CHEW[] = {"#         #", " ######### ", NULL};
static const char *const MOUTH_WAVY[] = {" ##   ##   ", "#  # #  # #", "    #    # ", NULL};
static const char *const MOUTH_TONGUE[] = {"#########", " #.....# ", "  ##.##  ", "   #.#   ", "   ###   ", NULL};
static const char *const MOUTH_TEETH[] = {"###########", "#.#.#.#.#.#", "#.#.#.#.#.#", "###########", NULL};

static const char *const MOUTH_LAUGH[] = {"#############", "#...........#", " #.........# ", " #...###...# ", "  #.#####.#  ", "   #######   ", NULL};
static const char *const MOUTH_SIDE[] = {"     ###", "#####   ", NULL};
static const char *const MOUTH_TALK[] = {" ####### ", "#.......#", "#.......#", "#..###..#", " #.###.# ", "  #####  ", NULL};

static const char *const SWEAT[] = {"  #  ", " #.# ", "#...#", "#...#", " ### ", NULL};
static const char *const TEAR[] = {" # ", "#.#", "#.#", " # ", NULL};
static const char *const BLUSH[] = {"#  #  #", " #  #  ", NULL};
static const char *const SPARKLE[] = {"   #   ", "   #   ", "  ###  ", "#######", "  ###  ", "   #   ", "   #   ", NULL};
static const char *const CROWN[] = {
    "#    #    #",
    "##  ###  ##",
    "###.###.###",
    "#.#.#.#.#.#",
    "#.........#",
    "###########", NULL};
static const char *const FLY_A[] = {"# #", " # ", NULL};
static const char *const FLY_B[] = {" # ", "###", NULL};
static const char *const SUN[] = {
    "    #    ",
    " #  #  # ",
    "  #####  ",
    "  #...#  ",
    "###...###",
    "  #...#  ",
    "  #####  ",
    " #  #  # ",
    "    #    ", NULL};
static const char *const MOON[] = {
    "  ####  ",
    " ###    ",
    "###     ",
    "###     ",
    "###     ",
    " ###    ",
    "  ####  ", NULL};
static const char *const ZZZ[] = {"#####", "   # ", "  #  ", " #   ", "#####", NULL};

const char *const gfx_poop_small[] = {
    "       ##         ",
    "      #..#        ",
    "       #..#       ",
    "     ###...###    ",
    "    #.........#   ",
    "    #.#######.#   ",
    "   #...........#  ",
    "  #.............# ",
    "  #.............# ",
    "   #############  ", NULL};

static const char *const ITEM_MEAL_ART[] = {
    "   # # #    ",
    "  # # #     ",
    "            ",
    "############",
    "#..#.#..#..#",
    " #.#..#.#.# ",
    "  #......#  ",
    "   ######   ", NULL};
static const char *const ITEM_VEG_ART[] = {
    "  ## ##   ",
    " #..#..#  ",
    "#.......# ",
    " #..#..#  ",
    "  ##.##   ",
    "    #.#   ",
    "    #.#   ",
    "    #.#   ",
    "    ###   ", NULL};
static const char *const ITEM_SNACK_ART[] = {
    "#########",
    "#.......#",
    "#.#...#.#",
    "#.......#",
    "#.#.#.#.#",
    "#..#.#..#",
    "#.......#",
    "#########", NULL};
static const char *const ITEM_WATER_ART[] = {
    "#.........#",
    "#.........#",
    "#.........#",
    "###########",
    " ######### ",
    " ######### ",
    "  #######  ", NULL};
static const char *const ITEM_PILL_ART[] = {
    "  #####   ",
    " #.....#  ",
    "#.......# ",
    "##########",
    "#########",
    " ####### ",
    "  #####   ", NULL};

/* ---- menu icons 16x16 ---- */
static const char *const IC_FEED[] = {
    "                ",
    "  # # #     ##  ",
    "  # # #    ###  ",
    "  # # #    ###  ",
    "  #####    ###  ",
    "  #####    ###  ",
    "   ###     ###  ",
    "    #      ###  ",
    "    #       ##  ",
    "    #       ##  ",
    "   ###      ##  ",
    "   ###      ##  ",
    "   ###      ##  ",
    "   ###     ###  ",
    "   ###     ###  ",
    "                ", NULL};
static const char *const IC_DRINK[] = {
    "                ",
    "       ##       ",
    "      ####      ",
    "      ####      ",
    "     ######     ",
    "    ########    ",
    "    #### ###    ",
    "   ##### ####   ",
    "   ###### ###   ",
    "   ###### ###   ",
    "   ##########   ",
    "   ##########   ",
    "    ########    ",
    "     ######     ",
    "                ",
    "                ", NULL};
static const char *const IC_POTTY[] = {
    "                ",
    "  ####          ",
    "  ####          ",
    "  ####          ",
    "  ####          ",
    "  ####          ",
    "  ############# ",
    "  ############# ",
    "   ###########  ",
    "    #########   ",
    "     #######    ",
    "      ####      ",
    "      ####      ",
    "     ######     ",
    "     ######     ",
    "                ", NULL};
static const char *const IC_CLEAN[] = {
    "            ##  ",
    " #         ##   ",
    "###       ##    ",
    " #       ##     ",
    "        ##      ",
    "       ##       ",
    "  #   ##        ",
    "     ######     ",
    "    #######     ",
    "   #########    ",
    "  ## ## ## #    ",
    " ## ## ## #     ",
    "## ## ## #      ",
    "# #  #  #       ",
    "                ",
    "                ", NULL};
static const char *const IC_PLAY[] = {
    "                ",
    "     ######     ",
    "   ##########   ",
    "  ###    #####  ",
    "  ##      ####  ",
    " ##        #### ",
    " ##        #### ",
    " ###      ##### ",
    " ####    ###### ",
    " ############## ",
    "  ############  ",
    "  ###########   ",
    "   ##########   ",
    "     ######     ",
    "                ",
    "                ", NULL};
static const char *const IC_MEDICINE[] = {
    "                ",
    " ############## ",
    " #            # ",
    " #    ####    # ",
    " #    ####    # ",
    " #    ####    # ",
    " # ########## # ",
    " # ########## # ",
    " # ########## # ",
    " # ########## # ",
    " #    ####    # ",
    " #    ####    # ",
    " #    ####    # ",
    " #            # ",
    " ############## ",
    "                ", NULL};
static const char *const IC_STATS[] = {
    "                ",
    "            ### ",
    "            ### ",
    "        ### ### ",
    "        ### ### ",
    "        ### ### ",
    "    ### ### ### ",
    "    ### ### ### ",
    "    ### ### ### ",
    "### ### ### ### ",
    "### ### ### ### ",
    "### ### ### ### ",
    "### ### ### ### ",
    "################",
    "                ",
    "                ", NULL};
static const char *const IC_LOG[] = {
    "                ",
    "  ############  ",
    "  #          #  ",
    "  # ######## #  ",
    "  #          #  ",
    "  # ######## #  ",
    "  #          #  ",
    "  # #####    #  ",
    "  #          #  ",
    "  #     ##   #  ",
    "  #    #  #  #  ",
    "  #   ###### #  ",
    "  #  ######## # ",
    "  ############  ",
    "                ",
    "                ", NULL};

const char *const *const gfx_icons[ICON_COUNT] = {
    IC_FEED, IC_DRINK, IC_POTTY, IC_CLEAN, IC_PLAY, IC_MEDICINE, IC_STATS, IC_LOG,
};

/* ---- Bristol stool scale, 32x6 ---- */
static const char *const B1[] = {
    "  ###      ###       ###        ",
    " #...#    #...#     #...#  ##   ",
    " #...#    #...#     #...# #..#  ",
    " #...#    #...#     #...# #..#  ",
    "  ###      ###       ###   ##   ",
    "                                ", NULL};
static const char *const B2[] = {
    "  ###  ###  ###  ###            ",
    " #...##...##...##...###         ",
    " #....................##        ",
    " #....................#.#      ",
    " #...##...##...##...###         ",
    "  ###  ###  ###  ###            ", NULL};
static const char *const B3[] = {
    "  #######################       ",
    " #......#.......#.......##      ",
    "#.........................#     ",
    "#.........................#     ",
    " #.....#.........#......##      ",
    "  #######################       ", NULL};
static const char *const B4[] = {
    "   ######################       ",
    " ##......................##     ",
    "#..........................#    ",
    "#..........................#    ",
    " ##......................##     ",
    "   ######################       ", NULL};
static const char *const B5[] = {
    "  ####     #####      ###       ",
    " #....#   #.....#    #...#      ",
    "#......# #.......#  #.....#     ",
    "#......# #.......#  #.....#     ",
    " #....#   #.....#    #...#      ",
    "  ####     #####      ###       ", NULL};
static const char *const B6[] = {
    "  # ## #  # #  ## # #           ",
    " #.#..##.#.##.#..#.#.#          ",
    "#....................#          ",
    " #...................#          ",
    "  #.#..#.##..#.##.#.#           ",
    "   # ##  #  ## # # #            ", NULL};
static const char *const B7[] = {
    "          #   #                 ",
    "      ####.###.####             ",
    "  ####............. ####        ",
    " #......................#       ",
    "  ######################        ",
    "                                ", NULL};

const char *const *const gfx_bristol[8] = {NULL, B1, B2, B3, B4, B5, B6, B7};

/* ------------------------------------------------------------------ pet */

static void sprite_c(gfx_t *g, const char *const *rows, int cx, int y, bool mirror)
{
    gfx_sprite(g, rows, cx - gfx_sprite_w(rows) / 2, y, 1, mirror);
}

/* Poop-swirl body: three stacked tiers and a curl on top. */
int gfx_draw_pet(gfx_t *g, int cx, int base_y, int squash, gfx_face_t face, bool talk, int look, int stage)
{
    /* size by stage: baby 70%, kid 85%, adult 100% */
    int pct = stage <= PET_STAGE_BABY ? 70 : (stage == PET_STAGE_KID ? 85 : 100);
#define SZ(v) (((v) * pct + 50) / 100)
    int sq = SZ(squash); /* +: squashed (wider, lower), -: stretched */
    int t = 2;

    /* shadow on the floor */
    for (int x = -SZ(26); x <= SZ(26); x += 2) gfx_px(g, cx + x, base_y + 1, GFX_BLACK);

    int ry1 = SZ(14) - sq, rx1 = SZ(28) + sq;
    int cy1 = base_y - ry1;
    int ry2 = SZ(12) - sq, rx2 = SZ(22) + sq;
    int cy2 = cy1 - ry1 - ry2 + SZ(9);
    int ry3 = SZ(9) - sq / 2, rx3 = SZ(14) + sq / 2;
    int cy3 = cy2 - ry2 - ry3 + SZ(7);
    int curl_y = cy3 - ry3 - SZ(2);

    /* curl */
    gfx_blob(g, cx + SZ(3) + look * 2, curl_y, SZ(7), SZ(5), t);
    gfx_ellipse_fill(g, cx + SZ(8) + look * 2, curl_y - SZ(5), SZ(3), SZ(3), GFX_BLACK);
    gfx_ellipse_fill(g, cx + SZ(7) + look * 2, curl_y - SZ(5), SZ(1), SZ(1), GFX_WHITE);
    gfx_blob(g, cx, cy3, rx3, ry3, t);
    gfx_blob(g, cx, cy2, rx2, ry2, t);
    gfx_blob(g, cx, cy1, rx1, ry1, t);
    /* swirl seams: an inner arc on each tier */
    for (int x = -rx2 + 6; x <= rx2 - 10; x++)
        if (((x + 100) / 3) % 2) gfx_px(g, cx + x, cy2 - ry2 + 3, GFX_BLACK);

    int ex = SZ(10), ey = cy2 - 2, my = cy1 - 2;
    int lx = look * 3;
    const char *const *eye = EYE_DOT, *const *mouth = MOUTH_SMILE;
    const char *const *eye2 = NULL; /* when not the same as the first */
    bool shades = false, sweat = false, tear = false, tear2 = false, blush = false, mirror_eye2 = true;

    switch (face) {
    case FACE_HAPPY: eye = EYE_HAPPY; mouth = MOUTH_GRIN; blush = true; break;
    case FACE_OK: break;
    case FACE_SAD: mouth = MOUTH_FROWN; tear = true; break;
    case FACE_HUNGRY: mouth = MOUTH_O; break;
    case FACE_THIRSTY: eye = EYE_DROOPY; mouth = MOUTH_TONGUE; break;
    case FACE_URGENT: eye = EYE_STRAIN; mouth = MOUTH_WAVY; sweat = true; mirror_eye2 = true; break;
    case FACE_SICK: eye = EYE_DROOPY; mouth = MOUTH_WAVY; break;
    case FACE_SLEEP: eye = EYE_CLOSED; mouth = MOUTH_O; break;
    case FACE_EAT_OPEN: eye = EYE_HAPPY; mouth = MOUTH_WIDE; break;
    case FACE_EAT_CLOSED: eye = EYE_HAPPY; mouth = MOUTH_CHEW; blush = true; break;
    case FACE_STRAIN: eye = EYE_STRAIN; mouth = MOUTH_TEETH; sweat = true; break;
    case FACE_BLEH: eye = EYE_STRAIN; mouth = MOUTH_TONGUE; break;
    case FACE_PROUD: eye = EYE_HAPPY; mouth = MOUTH_GRIN; blush = true; break;
    case FACE_SURPRISED: eye = EYE_BIG; mouth = MOUTH_O; break;
    case FACE_LAUGH: eye = EYE_HAPPY; mouth = MOUTH_LAUGH; blush = true; break;
    case FACE_CRY: eye = EYE_CLOSED; mouth = MOUTH_FROWN; tear = tear2 = true; break;
    case FACE_ANGRY: eye = EYE_ANGRY_L; mouth = MOUTH_TEETH; break;
    case FACE_LOVE: eye = EYE_HEART; mouth = MOUTH_GRIN; blush = true; break;
    case FACE_THINK: eye = EYE_UP; mouth = MOUTH_SIDE; mirror_eye2 = false; break;
    case FACE_WINK: eye2 = EYE_HAPPY; mouth = MOUTH_GRIN; break;
    case FACE_COOL: mouth = MOUTH_SIDE; shades = true; break;
    case FACE_SLEEPY: eye = EYE_DROOPY; mouth = MOUTH_O; break;
    default: break;
    }
    if (talk) mouth = MOUTH_TALK;
    if (!eye2) eye2 = eye;
    if (shades) {
        sprite_c(g, SHADES, cx + lx, ey - 3, false);
    } else {
        sprite_c(g, eye, cx - ex + lx, ey - gfx_sprite_h(eye) / 2, false);
        sprite_c(g, eye2, cx + ex + lx, ey - gfx_sprite_h(eye2) / 2, mirror_eye2);
    }
    sprite_c(g, mouth, cx + lx, my - gfx_sprite_h(mouth) / 2 + 1, false);
    if (blush) {
        sprite_c(g, BLUSH, cx - ex - SZ(6) + lx, ey + 6, false);
        sprite_c(g, BLUSH, cx + ex + SZ(6) + lx, ey + 6, false);
    }
    if (tear) sprite_c(g, TEAR, cx - ex - 2 + lx, ey + 5, false);
    if (tear2) sprite_c(g, TEAR, cx + ex + 2 + lx, ey + 5, false);
    if (sweat) {
        sprite_c(g, SWEAT, cx - rx2 - 2, cy2 - 6, false);
        sprite_c(g, SWEAT, cx + rx3 + 6, cy3 - 4, false);
    }
    if (face == FACE_SICK) {
        /* thermometer poking out of the mouth */
        gfx_line(g, cx + lx + 3, my + 1, cx + lx + 16, my - 6, GFX_BLACK);
        gfx_line(g, cx + lx + 3, my + 2, cx + lx + 16, my - 5, GFX_BLACK);
        gfx_ellipse_fill(g, cx + lx + 17, my - 6, 2, 2, GFX_BLACK);
    }
    return curl_y - SZ(9);
#undef SZ
}

void gfx_draw_egg(gfx_t *g, int cx, int base_y, int wobble)
{
    int x = cx + wobble;
    gfx_blob(g, x, base_y - 26, 20, 26, 2);
    gfx_ellipse_fill(g, x - 7, base_y - 36, 4, 3, GFX_BLACK);
    gfx_ellipse_fill(g, x + 8, base_y - 22, 5, 4, GFX_BLACK);
    gfx_ellipse_fill(g, x - 5, base_y - 12, 3, 2, GFX_BLACK);
    gfx_ellipse_fill(g, x + 6, base_y - 44, 2, 2, GFX_BLACK);
    for (int i = -26; i <= 26; i += 2) gfx_px(g, cx + i, base_y + 1, GFX_BLACK);
}

void gfx_draw_parcel(gfx_t *g, int cx, int base_y, int lean, int lid)
{
    enum { W = 76, H = 50, LID_W = 86, LID_H = 16 };
    int x = cx - W / 2, y = base_y - H;
    for (int i = -48; i <= 48; i += 2) gfx_px(g, cx + i, base_y + 1, GFX_BLACK);
    gfx_rect(g, x, y, W, H, GFX_BLACK);
    gfx_rect(g, x + 2, y, W - 4, H - 2, GFX_WHITE);
    /* paper with small poops, and the ribbon */
    static const char *const DOT[] = {"  #  ", " ### ", "#####", NULL};
    for (int j = 0; j < 4; j++)
        for (int i = 0; i < 4; i++)
            if (i != 1 || !(j & 1)) gfx_sprite(g, DOT, x + 6 + i * 19 + (j & 1) * 9, y + 5 + j * 11, 1, false);
    gfx_rect(g, cx - 7, y, 14, H - 2, GFX_WHITE);
    gfx_rect(g, cx - 5, y, 10, H, GFX_BLACK);
    /* the lid, with a bow; it tilts while the parcel shakes */
    int ly = y - LID_H + 4 - lid, lx = cx - LID_W / 2 + lean * 5;
    gfx_rect(g, lx, ly, LID_W, LID_H, GFX_BLACK);
    gfx_rect(g, lx + 2, ly + 2, LID_W - 4, LID_H - 4, GFX_WHITE);
    int bx = cx + lean * 5;
    gfx_rect(g, bx - 5, ly, 10, LID_H, GFX_BLACK);
    gfx_blob(g, bx - 13, ly - 8, 11, 7, 3);
    gfx_blob(g, bx + 13, ly - 8, 11, 7, 3);
    gfx_ellipse_fill(g, bx, ly - 6, 5, 5, GFX_BLACK);
}

static void draw_toilet(gfx_t *g, int x, int floor_y)
{
    /* side view, facing left. x = left edge of the bowl */
    gfx_rect(g, x + 22, floor_y - 52, 14, 26, GFX_BLACK);  /* tank */
    gfx_rect(g, x + 24, floor_y - 50, 10, 22, GFX_WHITE);
    gfx_rect(g, x + 30, floor_y - 47, 6, 3, GFX_BLACK);    /* handle */
    gfx_rect(g, x, floor_y - 28, 36, 4, GFX_BLACK);        /* seat */
    gfx_rect(g, x + 2, floor_y - 24, 32, 10, GFX_BLACK);   /* bowl */
    gfx_rect(g, x + 4, floor_y - 24, 28, 7, GFX_WHITE);
    gfx_rect(g, x + 10, floor_y - 14, 20, 14, GFX_BLACK);  /* pedestal */
    gfx_rect(g, x + 12, floor_y - 14, 16, 12, GFX_WHITE);
}

/* the seat and bowl again, in front of a sitting pet */
static void draw_toilet_front(gfx_t *g, int x, int floor_y)
{
    gfx_rect(g, x - 2, floor_y - 28, 40, 4, GFX_BLACK);
    gfx_rect(g, x + 2, floor_y - 24, 32, 10, GFX_BLACK);
    gfx_rect(g, x + 4, floor_y - 24, 28, 7, GFX_WHITE);
    gfx_rect(g, x + 10, floor_y - 14, 20, 14, GFX_BLACK);
    gfx_rect(g, x + 12, floor_y - 14, 16, 12, GFX_WHITE);
}

void gfx_draw_item(gfx_t *g, int item, int x, int y)
{
    const char *const *art = NULL;
    switch (item) {
    case ITEM_MEAL: art = ITEM_MEAL_ART; break;
    case ITEM_VEGGIES: art = ITEM_VEG_ART; break;
    case ITEM_SNACK: art = ITEM_SNACK_ART; break;
    case ITEM_WATER: art = ITEM_WATER_ART; break;
    case ITEM_PILL: art = ITEM_PILL_ART; break;
    case ITEM_POOP: art = gfx_poop_small; break;
    default: return;
    }
    gfx_sprite(g, art, x, y - gfx_sprite_h(art) * 2, 2, false);
}

static gfx_face_t face_for_mood(pet_mood_t m)
{
    switch (m) {
    case PET_MOOD_HAPPY: return FACE_HAPPY;
    case PET_MOOD_SAD: return FACE_SAD;
    case PET_MOOD_HUNGRY: return FACE_HUNGRY;
    case PET_MOOD_THIRSTY: return FACE_THIRSTY;
    case PET_MOOD_URGENT: return FACE_URGENT;
    case PET_MOOD_SICK: return FACE_SICK;
    case PET_MOOD_SLEEPING: return FACE_SLEEP;
    default: return FACE_OK;
    }
}

void gfx_draw_sparkles(gfx_t *g)
{
    gfx_sprite(g, SPARKLE, 20, 60, 1, false);
    gfx_sprite(g, SPARKLE, 60, 84, 1, false);
    gfx_sprite(g, SPARKLE, 140, 50, 1, false);
    gfx_sprite(g, SPARKLE, 118, 92, 1, false);
}

void gfx_draw_scene(gfx_t *g, const pet_t *p, const gfx_scene_t *s)
{
    const int floor_y = GFX_FLOOR_Y;
    gfx_clear(g, GFX_WHITE);

    /* window with sun or moon */
    int wx = 10, wy = 6;
    if (s->night) {
        gfx_rect(g, wx, wy, 44, 34, GFX_BLACK);
        gfx_sprite(g, MOON, wx + 26, wy + 6, 1, false);
        gfx_px(g, wx + 8, wy + 8, 0); gfx_px(g, wx + 16, wy + 22, 0); gfx_px(g, wx + 34, wy + 26, 0);
        gfx_px(g, wx + 12, wy + 28, 0); gfx_px(g, wx + 20, wy + 12, 0);
    } else {
        gfx_frame(g, wx, wy, 44, 34, 2, GFX_BLACK);
        gfx_sprite(g, SUN, wx + 26, wy + 5, 1, false);
    }
    gfx_rect(g, wx + 21, wy, 2, 34, GFX_BLACK);
    gfx_rect(g, wx, wy + 16, 44, 2, GFX_BLACK);

    /* floor */
    gfx_hline(g, 0, GFX_SCENE_W - 1, floor_y + 4, GFX_BLACK);
    gfx_hline(g, 0, GFX_SCENE_W - 1, floor_y + 5, GFX_BLACK);
    for (int x = 4; x < GFX_SCENE_W; x += 24) gfx_line(g, x, floor_y + 6, x - 6, GFX_SCENE_H - 1, GFX_BLACK);

    draw_toilet(g, 158, floor_y + 4);

    /* floor poops and flies */
    static const int px[PET_MAX_FLOOR] = {2, 22, 42, 128};
    for (int i = 0; !s->away && i < p->floor_poops && i < PET_MAX_FLOOR; i++) {
        int x = px[i], y = floor_y + 4 - gfx_sprite_h(gfx_poop_small);
        gfx_sprite(g, gfx_poop_small, x, y, 1, i & 1);
        int f = (s->frame + i) & 3;
        static const int fx[4] = {-2, 8, 12, 2}, fy[4] = {-10, -14, -8, -16};
        gfx_sprite(g, (s->frame & 1) ? FLY_A : FLY_B, x + fx[f], y + fy[f], 1, false);
        gfx_sprite(g, (s->frame & 1) ? FLY_B : FLY_A, x + fx[(f + 2) & 3], y + fy[(f + 2) & 3] - 4, 1, false);
    }

    if (!s->hide_pet && !s->away) {
        int cx = s->pet_x ? s->pet_x : 96;
        int base = floor_y + 2;
        if (p->stage == PET_STAGE_EGG) {
            gfx_draw_egg(g, cx, base, (s->frame & 1) ? 2 : -2);
        } else if (p->stage != PET_STAGE_GONE) {
            gfx_face_t face = s->face == FACE_AUTO ? face_for_mood(pet_mood(p)) : s->face;
            /* talking in its sleep would look odd: it is up, barely */
            if (face == FACE_SLEEP && s->talk) face = FACE_SLEEPY;
            int squash = 0;
            if (s->on_toilet) {
                cx = 176;
                base = floor_y + 4 - 22;
                squash = (s->frame & 1) ? 2 : 0;
            } else if (face != FACE_SLEEP && face != FACE_SICK) {
                squash = (s->frame & 1) ? 2 : -1;
            }
            int top = gfx_draw_pet(g, cx, base, squash, face, s->talk, s->look, p->stage);
            if (s->on_toilet) draw_toilet_front(g, 158, floor_y + 4);
            if (s->crown && !s->on_toilet) gfx_sprite(g, CROWN, cx - 3, top - 2, 1, false);
            if (face == FACE_SLEEP) {
                int z = s->frame & 1;
                gfx_sprite(g, ZZZ, cx + 26, base - 58 - z * 4, 1, false);
                gfx_sprite(g, ZZZ, cx + 34, base - 70 - z * 4, 2, false);
            }
            if (s->held_item) gfx_draw_item(g, s->held_item, cx - 52, base - 6);
        }
    }

    if (s->broom_x > 0) gfx_sprite(g, gfx_icons[ICON_CLEAN], s->broom_x, floor_y + 4 - 28, 2, true);

    if (s->sparkle) gfx_draw_sparkles(g);
}
