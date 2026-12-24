/* CaccaGotchi screens. See pet_ui.h. */
#include "pet_ui.h"

#include <stdio.h>
#include <string.h>

#include "pet_gfx.h"

#define W 200
#define H 200
#define TOP_H 16
#define SCENE_Y 17
#define BAR_Y 166
#define LABEL_Y 154
#define ANIM_MS 450
#define BUBBLE_MS 2600
#define MENU_IDLE_MS 30000
#define SAVE_EVERY_MS 300000

/* unscii plus the accented letters Italian needs (pet_font.c) */
#define FONT_S (&pet_font_8)
#define FONT_L (&pet_font_16)

/* ---------------------------------------------------------------- images */

/* in LVGL's image cache header, which lvgl.h does not always expose */
void lv_image_cache_drop(const void *src);

#define GIMG_BYTES(w, h) (8 + (((w) + 7) / 8) * (h))

typedef struct {
    lv_image_dsc_t dsc;
    gfx_t g;
} gimg_t;

static void gimg_init(gimg_t *gi, uint8_t *mem, int w, int h, bool inverted)
{
    int stride = (w + 7) / 8;
    /* LVGL I1: two lv_color32_t (B, G, R, A) then the rows */
    uint8_t white[4] = {0xFF, 0xFF, 0xFF, 0xFF}, black[4] = {0, 0, 0, 0xFF};
    memcpy(mem, inverted ? black : white, 4);
    memcpy(mem + 4, inverted ? white : black, 4);
    memset(&gi->dsc, 0, sizeof(gi->dsc));
    gi->dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    gi->dsc.header.cf = LV_COLOR_FORMAT_I1;
    gi->dsc.header.w = (uint32_t)w;
    gi->dsc.header.h = (uint32_t)h;
    gi->dsc.header.stride = (uint32_t)stride;
    gi->dsc.data_size = (uint32_t)(8 + stride * h);
    gi->dsc.data = mem;
    gi->g.w = w;
    gi->g.h = h;
    gi->g.stride = stride;
    gi->g.bits = mem + 8;
    gfx_clear(&gi->g, GFX_WHITE);
}

static void gimg_changed(gimg_t *gi, lv_obj_t *img)
{
    lv_image_cache_drop(&gi->dsc);
    if (img) {
        lv_image_set_src(img, &gi->dsc);
        lv_obj_invalidate(img);
    }
}

static uint8_t scene_mem[GIMG_BYTES(GFX_SCENE_W, GFX_SCENE_H)];
static uint8_t icon_mem[ICON_COUNT][2][GIMG_BYTES(16, 16)];
static uint8_t big_mem[GIMG_BYTES(96, 24)];
static uint8_t item_mem[3][GIMG_BYTES(24, 20)];
static uint8_t pet_mem[GIMG_BYTES(72, 72)];

static gimg_t scene_img, icon_img[ICON_COUNT][2], big_img, item_img[3], pet_img;

/* ---------------------------------------------------------------- state */

typedef enum {
    SCR_HOME, SCR_FOOD, SCR_STATS, SCR_LOG, SCR_BRISTOL, SCR_GAME, SCR_ANIM, SCR_RESULT, SCR_GONE, SCR_NOTICE, SCR_WEIGHT, SCR_CONFIRM,
    SCR_GIFT, SCR_CARD, SCR_OFF, SCR_WELCOME,
} screen_t;

/* Rows of the Stats screen, in BOOT order. The stats page has none (SET_STATS
 * shows it), language, volume and updates are on the settings page, the wake
 * word rows on the listening page, the battery has its own page, then the options page (holiday,
 * new egg, gift, Wi-Fi reset). Rows the platform does not offer are skipped. */
typedef enum { SET_STATS, SET_LANG, SET_VOLUME, SET_UPDATE, SET_SERVER, SET_VOICE, SET_WAKE, SET_DOZE, SET_POWER, SET_HOLIDAY, SET_NEW_EGG, SET_GIFT, SET_WIFI, SET_COUNT } set_item_t;

typedef enum {
    ANIM_NONE, ANIM_EAT, ANIM_DRINK, ANIM_POTTY, ANIM_POTTY_FAIL, ANIM_FLUSH, ANIM_MEDICINE, ANIM_NO, ANIM_CHEER, ANIM_EAT_POOP,
} anim_t;

static const char *const MENU_LABELS[PET_LANG_COUNT][ICON_COUNT] = {
    {"Mangia", "Bevi", "Vasino", "Pulisci", "Gioca", "Medicina", "Stato", "Diario cacca"},
    {"Feed", "Drink", "Potty", "Clean", "Play", "Medicine", "Stats", "Poop log"},
};

#define GIFT_MESSAGE_LEN 100
#define GIFT_FROM_LEN    20

/* Saved as "gift". Append only, like pet_t. */
typedef struct {
    uint8_t wrapped;
    char message[GIFT_MESSAGE_LEN + 1];
    char from[GIFT_FROM_LEN + 1];
    uint8_t greet; /* opened, the new owner not yet greeted (pet_ui_welcome) */
} gift_t;
#define KIND_GIFT 0x31544647u /* "GFT1" */

static struct {
    pet_platform_t pf;
    pet_t pet;

    lv_obj_t *root, *top_left, *top_right, *attn, *batt, *batt_fill, *scene, *bubble, *bubble_label, *sel_label, *away, *away_label;
    lv_obj_t *cells[ICON_COUNT], *icons[ICON_COUNT];
    lv_obj_t *ov; /* full-screen overlay for menus */
    lv_obj_t *ov_rows[8];
    int ov_nrows;

    screen_t screen;
    int sel;      /* home menu selection */
    int msel;     /* overlay menu selection */
    uint32_t now_ms, last_input_ms, next_frame_ms, last_save_ms, bubble_until;
    int frame;
    bool dirty;
    /* battery: the device dozes (pet_ui_set_dozing); shown_sig is what the
     * home screen showed at its last draw (visible_sig) */
    bool dozing;
    uint32_t shown_sig;

    /* animation */
    anim_t anim;
    int anim_step, anim_steps, anim_arg;
    uint32_t anim_next;
    int floor_override; /* poops still shown while sweeping, -1 = none */
    pet_result_t anim_res;

    /* game */
    int round, wins, guess, dir;
    bool reveal;
    uint32_t game_next;

    /* bristol and weight pickers */
    int bristol, weight_hg;

    char status[32];

    /* the voice */
    gfx_face_t emotion; /* FACE_AUTO: its own mood */
    bool speaking, talking;

    /* Wi-Fi setup screen (pet_ui_wifi_setup) */
    char setup_ssid[33], setup_url[40];
    enum { SETUP_NO, SETUP_JOIN, SETUP_SIGN_IN } setup; /* what the notice on screen is */
    uint32_t setup_alone_ms; /* the last tick with a phone on the hotspot */

    /* gift: opening is the step of the unwrapping animation, 0 = not started */
    gift_t gift;
    int opening;
    uint32_t opening_next;
    char waiting_notice[320]; /* came while the parcel was on screen, or the egg hatching */
    bool waiting_setup;       /* the same, for the Wi-Fi setup screen */
    /* after the card the egg hatches at once: the new owner is looking now, and
     * the Wi-Fi setup is next */
    enum { HATCH_NO, HATCH_EGG, HATCH_HELLO, HATCH_WIFI } hatching;
    uint32_t hatch_next;

    /* battery warnings: the last level warned about, 0 = none */
    int batt_warned;
    uint32_t batt_next;
    bool batt_low;

    /* no clock since power on: the pet lives on by the uptime */
    bool guessing_time;
    uint32_t guess_ms;
    int64_t guess_from;
    uint32_t start_ms; /* the first tick */
    bool started;

    /* diary page */
    bool log_pet; /* the pet's poops instead of the owner's */
    int log_page;

    /* Stats screen: the selected setting (set_item_t) and, on the confirm
     * screen, which reset is asked */
    int set_sel;
    int confirm_what;
    bool confirm_home; /* asked from the home screen: go back there */
    int wake_mode;
    int doze_min;
    int volume;
    int update_status; /* pet_update_status_t */
    int server;        /* pet_server_t, read when the Stats screen opens */
    int voice;         /* local server voice, read when the Stats screen opens */

    /* menu action waiting for its animation to end before pf.acted */
    bool via_tool; /* inside pet_ui_do: not the owner's own menu action */
    bool acted_pending;
    pet_action_t acted_action;
    int acted_arg, acted_arg2;
} ui;

/* ---------------------------------------------------------------- helpers */

static int64_t clock_s(void) { return ui.pf.now ? ui.pf.now() : 0; }

static bool clock_ok(void) { return clock_s() >= PET_MIN_VALID_TIME; }

/* The pet's time: the clock, or without one the time it last knew plus the time
 * since then (see check_clock). */
static int64_t now_s(void)
{
    if (ui.guessing_time) return ui.guess_from + (ui.now_ms - ui.guess_ms) / 1000;
    return clock_s();
}

static uint32_t rnd(void) { return ui.pf.random ? ui.pf.random() : (uint32_t)lv_rand(0, 0x7FFFFFFF); }

static void beep(pet_beep_t k)
{
    if (ui.pf.beep) ui.pf.beep(k);
}

static void local_hm(int64_t t, int *h, int *m)
{
    int64_t s = t + (int64_t)ui.pet.utc_offset_min * 60;
    s %= 86400;
    if (s < 0) s += 86400;
    *h = (int)(s / 3600);
    *m = (int)(s / 60 % 60);
}

static lv_obj_t *mk_label(lv_obj_t *parent, const lv_font_t *font, const char *text)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_black(), 0);
    lv_label_set_text(l, text);
    return l;
}

static lv_obj_t *mk_box(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static void invert_box(lv_obj_t *o, bool inv)
{
    lv_obj_set_style_bg_color(o, inv ? lv_color_black() : lv_color_white(), 0);
    uint32_t n = lv_obj_get_child_count(o);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
        if (lv_obj_check_type(c, &lv_label_class))
            lv_obj_set_style_text_color(c, inv ? lv_color_white() : lv_color_black(), 0);
    }
}

static uint8_t save_buf[PET_SAVE_MAX];

static void save(void)
{
    size_t n = pet_save(&ui.pet, save_buf, sizeof save_buf);
    if (ui.pf.save && n) ui.pf.save("pet2", save_buf, n);
    ui.last_save_ms = ui.now_ms;
}

static void save_diary(void)
{
    size_t n = pet_diary_save(save_buf, sizeof save_buf);
    if (ui.pf.save && n) ui.pf.save("diary", save_buf, n);
}

static void save_gift(void)
{
    size_t n = pet_pack(KIND_GIFT, &ui.gift, sizeof ui.gift, save_buf, sizeof save_buf);
    if (ui.pf.save && n) ui.pf.save("gift", save_buf, n);
}

/* Drop a multi-byte character that snprintf cut in half (Italian accents are 2 bytes). */
static void utf8_trim(char *s)
{
    size_t n = strlen(s), i = n;
    while (i > 0 && ((unsigned char)s[i - 1] & 0xC0) == 0x80) i--;  /* continuation bytes */
    if (i == 0 || ((unsigned char)s[i - 1] & 0x80) == 0) return;     /* ends in ASCII */
    unsigned char lead = (unsigned char)s[i - 1];
    size_t need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : 2;
    if (n - (i - 1) < need) s[i - 1] = '\0';
}

/* ---------------------------------------------------------------- bubble */

static void say(const char *text, uint32_t ms)
{
    if (!text || !*text) return;
    lv_label_set_text(ui.bubble_label, text);
    lv_obj_remove_flag(ui.bubble, LV_OBJ_FLAG_HIDDEN);
    ui.bubble_until = ui.now_ms + (ms ? ms : BUBBLE_MS);
}

static void hide_bubble(void)
{
    lv_obj_add_flag(ui.bubble, LV_OBJ_FLAG_HIDDEN);
    ui.bubble_until = 0;
}

/* ---------------------------------------------------------------- scene */

static bool is_night(void)
{
    int h, m;
    local_hm(now_s(), &h, &m);
    return h >= 20 || h < 7;
}

static void draw_scene(void)
{
    gfx_scene_t s;
    memset(&s, 0, sizeof(s));
    s.face = FACE_AUTO;
    s.frame = ui.frame;
    s.night = is_night();
    s.crown = ui.pet.golden_poops >= 5;
    s.away = ui.pet.holiday;
    s.sparkle = ui.hatching == HATCH_HELLO;

    pet_t shown = ui.pet;
    if (ui.screen == SCR_ANIM) {
        int st = ui.anim_step;
        switch (ui.anim) {
        case ANIM_EAT:
            s.face = (st & 1) ? FACE_EAT_CLOSED : FACE_EAT_OPEN;
            if (st < 4) s.held_item = ITEM_MEAL + ui.anim_arg;
            break;
        case ANIM_EAT_POOP:
            s.face = (st & 1) ? FACE_EAT_CLOSED : FACE_EAT_OPEN;
            if (st < 4) s.held_item = ITEM_POOP;
            if (st == 4) s.face = FACE_PROUD;
            break;
        case ANIM_DRINK:
            s.face = (st & 1) ? FACE_EAT_CLOSED : FACE_EAT_OPEN;
            if (st < 4) s.held_item = ITEM_WATER;
            break;
        case ANIM_MEDICINE:
            s.face = st < 2 ? ((st & 1) ? FACE_EAT_CLOSED : FACE_EAT_OPEN) : FACE_BLEH;
            if (st < 2) s.held_item = ITEM_PILL;
            break;
        case ANIM_POTTY:
            s.on_toilet = true;
            s.face = st < 4 ? FACE_STRAIN : (st == 4 ? FACE_SURPRISED : FACE_PROUD);
            break;
        case ANIM_POTTY_FAIL:
            s.on_toilet = true;
            s.face = st < 3 ? FACE_STRAIN : FACE_SAD;
            break;
        case ANIM_FLUSH:
            s.face = FACE_HAPPY;
            s.broom_x = 4 + st * 22;
            /* the broom sweeps the poops away one by one */
            if (ui.floor_override >= 0 && st < 4)
                shown.floor_poops = (uint8_t)(ui.floor_override > st ? ui.floor_override - st : 0);
            s.sparkle = st >= 4;
            break;
        case ANIM_NO:
            s.face = FACE_SAD;
            s.look = (st & 1) ? 1 : -1;
            break;
        case ANIM_CHEER:
            s.face = (st & 1) ? FACE_PROUD : FACE_HAPPY;
            s.sparkle = st & 1;
            break;
        default: break;
        }
        s.frame = st;
    } else if (ui.screen == SCR_GAME) {
        s.face = ui.reveal ? (ui.guess == ui.dir ? FACE_HAPPY : FACE_SURPRISED) : FACE_OK;
        s.look = ui.reveal ? ui.dir : 0;
        s.pet_x = 100;
        shown.floor_poops = 0;
    } else {
        s.face = ui.emotion;
        s.talk = ui.speaking && (ui.frame & 1);
    }
    gfx_draw_scene(&scene_img.g, &shown, &s);
    gimg_changed(&scene_img, ui.scene);
}

/* ---------------------------------------------------------------- top bar & menu bar */

static bool needs_attention(void)
{
    const pet_t *p = &ui.pet;
    if (p->stage == PET_STAGE_EGG || p->stage == PET_STAGE_GONE || p->holiday) return false;
    pet_mood_t m = pet_mood(p);
    return m == PET_MOOD_URGENT || m == PET_MOOD_SICK || m == PET_MOOD_HUNGRY || m == PET_MOOD_THIRSTY ||
           p->floor_poops > 0 || (p->happiness < 20 && !p->asleep);
}

/* Battery icon left of the clock: an outline with a fill in quarters (so
 * the e-paper only redraws when a quarter is crossed), full while charged.
 * Charging shows its percentage in place of the name (update_top). */
static int batt_quarters(int state, int pct)
{
    int q = state == PET_BATT_FULL ? 4 : (pct + 12) / 25;
    if (q > 4) q = 4;
    if (q == 0 && pct > 0) q = 1; /* something left: one bar until empty */
    return q;
}

static void update_battery(int state, int pct)
{
    if (state == PET_BATT_NONE) {
        lv_obj_add_flag(ui.batt, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_remove_flag(ui.batt, LV_OBJ_FLAG_HIDDEN);
    static const int steps[5] = {0, 2, 5, 7, 9}; /* inner width 9 px */
    int w = steps[batt_quarters(state, pct)];
    if (w > 0) {
        lv_obj_remove_flag(ui.batt_fill, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_width(ui.batt_fill, w);
    } else {
        lv_obj_add_flag(ui.batt_fill, LV_OBJ_FLAG_HIDDEN);
    }
}

static void update_top(void)
{
    char buf[32];
    const pet_t *p = &ui.pet;
    if (ui.status[0]) snprintf(buf, sizeof buf, "%s", ui.status);
    else if (p->stage == PET_STAGE_EGG) snprintf(buf, sizeof buf, PET_TR("%s  uovo", "%s  egg"), p->name);
    else snprintf(buf, sizeof buf, PET_TR("%s %s %ugg", "%s %s %ud"), p->name, pet_stage_label((pet_stage_t)p->stage),
                  (unsigned)pet_age_days(p, now_s()));
    int batt_pct = 0;
    int batt = ui.pf.battery ? ui.pf.battery(&batt_pct) : PET_BATT_NONE;
    if (batt_pct < 0) batt_pct = 0;
    if (batt_pct > 100) batt_pct = 100;
    if (!ui.status[0] && batt == PET_BATT_CHARGING)
        snprintf(buf, sizeof buf, PET_TR("In carica %d%%", "Charging %d%%"), batt_pct);
    else if (!ui.status[0] && ui.batt_low)
        snprintf(buf, sizeof buf, "%s", PET_TR("Caricami!", "Charge me!"));
    if (!ui.status[0] && !ui.batt_low && !ui.hatching && ui.pf.offline && ui.pf.offline())
        snprintf(buf, sizeof buf, "%s", PET_TR("Senza Wi-Fi", "No Wi-Fi"));
    lv_label_set_text(ui.top_left, buf);
    update_battery(batt, batt_pct);
    int h, m;
    local_hm(now_s(), &h, &m);
    /* dozing: the screen is not redrawn every minute, so a clock would show the
     * wrong time; the pet sleeps until a button wakes the device */
    if (ui.dozing) snprintf(buf, sizeof buf, "Zzz");
    else if (!clock_ok()) snprintf(buf, sizeof buf, "--:--");
    else snprintf(buf, sizeof buf, "%02d:%02d", h, m);
    lv_label_set_text(ui.top_right, buf);
    if (needs_attention() && (ui.frame & 1)) lv_obj_remove_flag(ui.attn, LV_OBJ_FLAG_HIDDEN);
    else if (needs_attention()) lv_obj_remove_flag(ui.attn, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(ui.attn, LV_OBJ_FLAG_HIDDEN);
}

/* Under the scene: the selected menu item, or what the buttons do for the voice
 * (not right after a button: the owner may be looking for a menu item). */
#define LABEL_MENU_MS 4000

static void update_label(void)
{
    const char *text = MENU_LABELS[pet_lang][ui.sel];
    if (ui.dozing) text = PET_TR("Un tasto mi sveglia", "Any button wakes me");
    else if (ui.talking && ui.now_ms - ui.last_input_ms >= LABEL_MENU_MS)
        text = PET_TR("Tieni BOOT: fine chat", "Hold BOOT: end the chat");
    if (strcmp(lv_label_get_text(ui.sel_label), text) != 0) lv_label_set_text(ui.sel_label, text);
}

static void update_bar(void)
{
    for (int i = 0; i < ICON_COUNT; i++) {
        bool on = i == ui.sel;
        lv_obj_set_style_bg_color(ui.cells[i], on ? lv_color_black() : lv_color_white(), 0);
        lv_image_set_src(ui.icons[i], &icon_img[i][on].dsc);
    }
    update_label();
}

static void update_away(void)
{
    if (ui.pet.holiday && ui.screen == SCR_HOME) {
        lv_label_set_text(ui.away_label, PET_TR("SONO DALLA NONNA!\n\nQui il tempo è fermo.\nPWR: torna a casa",
                                                "I'M AT GRANDMA'S!\n\nTime stands still.\nPWR: come home"));
        lv_obj_remove_flag(ui.away, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(ui.away, LV_OBJ_FLAG_HIDDEN);
    }
}

static void show_home_widgets(bool show)
{
    lv_obj_t *objs[] = {ui.sel_label};
    for (size_t i = 0; i < sizeof objs / sizeof objs[0]; i++) {
        if (show) lv_obj_remove_flag(objs[i], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(objs[i], LV_OBJ_FLAG_HIDDEN);
    }
    for (int i = 0; i < ICON_COUNT; i++) {
        if (show) lv_obj_remove_flag(ui.cells[i], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(ui.cells[i], LV_OBJ_FLAG_HIDDEN);
    }
}

/* ---------------------------------------------------------------- overlay screens */

static void close_overlay(void)
{
    if (ui.ov) lv_obj_delete(ui.ov);
    ui.ov = NULL;
    ui.ov_nrows = 0;
}

static lv_obj_t *open_overlay(const char *title)
{
    close_overlay();
    hide_bubble();
    ui.ov = mk_box(ui.root, 0, 0, W, H);
    if (title) {
        lv_obj_t *t = mk_box(ui.ov, 0, 0, W, 20);
        lv_obj_set_style_bg_color(t, lv_color_black(), 0);
        lv_obj_t *l = mk_label(t, FONT_L, title);
        lv_obj_set_style_text_color(l, lv_color_white(), 0);
        lv_obj_align(l, LV_ALIGN_LEFT_MID, 6, 0);
    }
    return ui.ov;
}

static void hint(const char *text)
{
    lv_obj_t *l = mk_label(ui.ov, FONT_S, text);
    lv_obj_align(l, LV_ALIGN_BOTTOM_MID, 0, -3);
    lv_obj_t *line = mk_box(ui.ov, 0, H - 15, W, 1);
    lv_obj_set_style_bg_color(line, lv_color_black(), 0);
}

static lv_obj_t *menu_row(int y, int h, const char *text, gimg_t *pic)
{
    lv_obj_t *row = mk_box(ui.ov, 4, y, W - 8, h);
    lv_obj_set_style_radius(row, 4, 0);
    if (pic) {
        lv_obj_t *im = lv_image_create(row);
        lv_image_set_src(im, &pic->dsc);
        lv_obj_align(im, LV_ALIGN_LEFT_MID, 6, 0);
    }
    lv_obj_t *l = mk_label(row, h >= 22 ? FONT_L : FONT_S, text);
    lv_obj_align(l, LV_ALIGN_LEFT_MID, pic ? 40 : 8, 0);
    ui.ov_rows[ui.ov_nrows++] = row;
    return row;
}

static void menu_highlight(void)
{
    for (int i = 0; i < ui.ov_nrows; i++) invert_box(ui.ov_rows[i], i == ui.msel);
}

static void go_home(void);

static void show_food(void)
{
    ui.screen = SCR_FOOD;
    ui.msel = 0;
    open_overlay(PET_TR("MANGIA", "FEED"));
    for (int i = 0; i < PET_FOOD_COUNT; i++) menu_row(26 + i * 36, 32, pet_food_name((pet_food_t)i), &item_img[i]);
    menu_row(26 + 3 * 36, 24, PET_TR("Indietro", "Back"), NULL);
    menu_highlight();
    hint(PET_TR("BOOT avanti  PWR ok", "BOOT next   PWR ok"));
}

static lv_obj_t *stat_row(int y, const char *name, int value)
{
    lv_obj_t *l = mk_label(ui.ov, FONT_S, name);
    lv_obj_set_pos(l, 6, y + 2);
    lv_obj_t *bar = mk_box(ui.ov, 72, y, 120, 12);
    lv_obj_set_style_border_width(bar, 2, 0);
    lv_obj_set_style_border_color(bar, lv_color_black(), 0);
    int w = (116 - 4) * value / 100;
    if (w > 0) {
        lv_obj_t *fill = mk_box(bar, 2, 2, w, 8);
        lv_obj_set_style_bg_color(fill, lv_color_black(), 0);
    }
    return bar;
}

static void show_power(void)
{
    ui.screen = SCR_STATS;
    open_overlay(PET_TR("BATTERIA", "BATTERY"));
    pet_power_t pw;
    memset(&pw, 0, sizeof pw);
    pw.percent = -1;
    pw.minutes_left = -1;
    pw.est_ma = -1;
    if (ui.pf.power) ui.pf.power(&pw);
    char buf[200], left[24];
    if (pw.minutes_left == -2) snprintf(left, sizeof left, PET_TR("in carica/USB", "charging/USB"));
    else if (pw.minutes_left < 0) snprintf(left, sizeof left, PET_TR("calcolo...", "estimating..."));
    else snprintf(left, sizeof left, "~%dh%02d", pw.minutes_left / 60, pw.minutes_left % 60);
    int n = 0;
    if (pw.percent >= 0)
        n += snprintf(buf + n, sizeof buf - n, PET_TR("Livello: %d%% %d.%02dV\n", "Level: %d%% %d.%02dV\n"), pw.percent,
                      pw.millivolts / 1000, pw.millivolts % 1000 / 10);
    else
        n += snprintf(buf + n, sizeof buf - n, PET_TR("Livello: ?\n", "Level: ?\n"));
    n += snprintf(buf + n, sizeof buf - n, PET_TR("Durata: %s\n\nDall'accensione:\n", "Time left: %s\n\nSince power-on:\n"), left);
    n += snprintf(buf + n, sizeof buf - n, PET_TR(" Attivo   %3d%%\n Ascolto  %3d%%\n Riposo   %3d%%\n",
                                                  " Busy     %3d%%\n Listening%3d%%\n Resting  %3d%%\n"),
                  pw.busy_pct, pw.listen_pct, pw.rest_pct);
    if (pw.est_ma >= 0)
        snprintf(buf + n, sizeof buf - n, PET_TR("\nConsumo stimato: ~%d mA", "\nEstimated draw: ~%d mA"), pw.est_ma);
    lv_obj_t *l = mk_label(ui.ov, FONT_S, buf);
    lv_obj_set_pos(l, 6, 28);
    hint(PET_TR("BOOT avanti", "BOOT next"));
}

static bool set_available(int item)
{
    switch (item) {
    case SET_VOLUME: return ui.pf.load_volume != NULL && ui.pf.save_volume != NULL;
    case SET_UPDATE: return ui.pf.check_update != NULL;
    case SET_SERVER: return ui.pf.load_server != NULL && ui.pf.save_server != NULL;
    case SET_VOICE:
        return ui.pf.load_voice != NULL && ui.pf.save_voice != NULL && ui.server == PET_SERVER_LOCAL;
    case SET_WAKE: return ui.pf.load_wake_mode != NULL;
    case SET_DOZE:
        return ui.pf.load_wake_mode != NULL && ui.pf.load_doze_min != NULL &&
               (ui.wake_mode == PET_WAKE_AUTO || ui.wake_mode == PET_WAKE_AUTO_NIGHT_OFF);
    case SET_POWER: return ui.pf.power != NULL;
    case SET_HOLIDAY: return ui.pet.stage != PET_STAGE_GONE;
    case SET_WIFI: return ui.pf.reset_wifi != NULL;
    default: return item >= 0 && item < SET_COUNT;
    }
}

static int set_next(int item)
{
    do item = (item + 1) % SET_COUNT;
    while (!set_available(item));
    return item;
}

static lv_obj_t *set_row(int y, const char *text, bool selected)
{
    lv_obj_t *row = mk_box(ui.ov, 4, y, W - 8, 18);
    lv_obj_set_style_radius(row, 4, 0);
    lv_obj_t *l = mk_label(row, FONT_S, text);
    lv_obj_align(l, LV_ALIGN_LEFT_MID, 6, 0);
    invert_box(row, selected);
    return row;
}

/* Options page: holiday, new egg, gift, forget the Wi-Fi. The text explains
 * the selected row. */
static void show_options(void)
{
    ui.screen = SCR_STATS;
    open_overlay(PET_TR("OPZIONI", "OPTIONS"));
    const char *text;
    switch (ui.set_sel) {
    case SET_HOLIDAY:
        text = ui.pet.holiday ? PET_TR("Sono dalla nonna. Qui\nè tutto fermo finché\nnon mi fai tornare.",
                                       "I'm at grandma's. All\nstands still until you\nbring me home.")
                              : PET_TR("Parti? Mandami dalla\nnonna: niente fame,\nniente cacche, il\ntempo si ferma.",
                                       "Going away? Send me to\ngrandma's: no hunger,\nno poops, time stands\nstill.");
        break;
    case SET_NEW_EGG:
        text = PET_TR("Ricomincia da capo\ncon un pet nuovo. Il\ntuo diario resta.", "Start over with a new\npet. Your diary stays.");
        break;
    case SET_GIFT:
        text = PET_TR("Incarta il dispositivo:\nchi lo riceve trova un\npacco da scartare e il\ntuo biglietto. Il testo\ndettalo a voce: \"scrivi\nil biglietto...\"",
                      "Wrap the device: whoever\ngets it finds a parcel\nto open and your card.\nDictate the text: \"write\nthe gift card...\"");
        break;
    default:
        text = PET_TR("Dimentica la rete e\nriapre l'hotspot di\nsetup. Il pet resta.", "Forget the network and\nopen the setup hotspot.\nThe pet stays.");
        break;
    }
    lv_obj_t *l = mk_label(ui.ov, FONT_S, text);
    lv_obj_set_pos(l, 6, 28);
    static const int items[] = {SET_HOLIDAY, SET_NEW_EGG, SET_GIFT, SET_WIFI};
    int y = 165;
    for (int i = 3; i >= 0; i--) {
        if (!set_available(items[i])) continue;
        const char *name = items[i] == SET_HOLIDAY ? (ui.pet.holiday ? PET_TR("Torna dalla vacanza", "Back from holiday")
                                                                     : PET_TR("Vacanza dalla nonna", "Holiday at grandma's"))
                           : items[i] == SET_NEW_EGG ? PET_TR("Nuovo uovo", "New egg")
                           : items[i] == SET_GIFT    ? PET_TR("Incarta come regalo", "Wrap as a gift")
                                                     : "Reset Wi-Fi";
        set_row(y, name, ui.set_sel == items[i]);
        y -= 20;
    }
    hint(PET_TR("BOOT avanti PWR scegli", "BOOT next  PWR choose"));
}

int pet_wake_mode_normalize(int mode)
{
    switch (mode) {
    case PET_WAKE_NIGHT_OFF:
    case PET_WAKE_AUTO_NIGHT_OFF: return PET_WAKE_AUTO_NIGHT_OFF;
    case PET_WAKE_OFF: return PET_WAKE_OFF;
    case PET_WAKE_ON: return PET_WAKE_ON;
    default: return PET_WAKE_AUTO; /* AUTO, unknown */
    }
}

static int next_wake_mode(int mode)
{
    switch (mode) {
    case PET_WAKE_AUTO: return PET_WAKE_AUTO_NIGHT_OFF;
    case PET_WAKE_AUTO_NIGHT_OFF: return PET_WAKE_ON;
    case PET_WAKE_ON: return PET_WAKE_OFF;
    default: return PET_WAKE_AUTO;
    }
}

static const int VOLUME_CHOICES[] = PET_VOLUME_CHOICES;
#define VOLUME_NCHOICES ((int)(sizeof VOLUME_CHOICES / sizeof VOLUME_CHOICES[0]))

/* The next choice above the current volume (which may have been set by voice
 * to any value), up to the platform's cap, back to the lowest after it. */
static int next_volume(int v)
{
    int max = ui.pf.max_volume ? ui.pf.max_volume() : 100;
    if (max <= 0) max = 100;
    for (int i = 0; i < VOLUME_NCHOICES; i++)
        if (VOLUME_CHOICES[i] > v && VOLUME_CHOICES[i] <= max) return VOLUME_CHOICES[i];
    if (v < max) return max; /* a cap between two choices is the loudest one */
    return VOLUME_CHOICES[0];
}

static const int DOZE_CHOICES[] = PET_DOZE_CHOICES;
#define DOZE_NCHOICES ((int)(sizeof DOZE_CHOICES / sizeof DOZE_CHOICES[0]))

static int next_doze_min(int min)
{
    for (int i = 0; i < DOZE_NCHOICES; i++)
        if (DOZE_CHOICES[i] > min) return DOZE_CHOICES[i];
    return DOZE_CHOICES[0];
}

/* Listening page: wake word mode and, for the auto modes, the doze time. */
static void show_listening(void)
{
    ui.screen = SCR_STATS;
    open_overlay(PET_TR("ASCOLTO", "LISTENING"));
    char buf[256];
    bool has_doze = ui.pf.load_doze_min != NULL;
    if (ui.wake_mode == PET_WAKE_OFF)
        snprintf(buf, sizeof buf, "%s",
                 PET_TR("Non sento \"Ciao\nCaccaGotchi\". Per\nparlarmi tieni BOOT.\n\nLa batteria dura di\npiù.",
                        "I don't hear \"Ciao\nCaccaGotchi\". To talk\nto me, hold BOOT.\n\nThe battery lasts\nlonger."));
    else if (ui.wake_mode == PET_WAKE_ON)
        snprintf(buf, sizeof buf, "%s",
                 PET_TR("Sento \"Ciao\nCaccaGotchi\" sempre,\ngiorno e notte, senza\npisolini.\n\nLa batteria dura\nmolto meno (ore).",
                        "I always hear \"Ciao\nCaccaGotchi\", day\nand night, no dozing.\n\nThe battery runs out\nmuch sooner (hours)."));
    else if (has_doze)
        snprintf(buf, sizeof buf,
                 PET_TR("Dopo %d min senza\ntasti mi addormento:\nniente wake word né\nWi-Fi. Premi un tasto\nper svegliarmi e\nriaverli.\n\nCon l'USB ascolto\nsempre.%s",
                        "After %d min with no\nbutton I fall asleep:\nno wake word, no\nWi-Fi. Press a button\nto wake me and get\nthem back.\n\nOn USB power I always\nlisten.%s"),
                 ui.doze_min,
                 ui.wake_mode == PET_WAKE_AUTO_NIGHT_OFF ? PET_TR("\nDi notte (22-7) non\nascolto.", "\nAt night (22-7) I\ndon't listen.") : "");
    else
        snprintf(buf, sizeof buf, "%s",
                 ui.wake_mode == PET_WAKE_AUTO_NIGHT_OFF
                     ? PET_TR("Sento \"Ciao\nCaccaGotchi\", ma\nnon di notte (22-7).", "I hear \"Ciao\nCaccaGotchi\", but\nnot at night (22-7).")
                     : PET_TR("Sento \"Ciao\nCaccaGotchi\".", "I hear \"Ciao\nCaccaGotchi\"."));
    lv_obj_t *l = mk_label(ui.ov, FONT_S, buf);
    lv_obj_set_pos(l, 6, 28);
    static const char *const MODE_LABELS[PET_LANG_COUNT][4] = {
        {"Auto", "Auto, spento di notte", "Sempre acceso", "Spento"},
        {"Auto", "Auto, off at night", "Always on", "Off"},
    };
    int m = ui.wake_mode == PET_WAKE_AUTO ? 0 : ui.wake_mode == PET_WAKE_AUTO_NIGHT_OFF ? 1 : ui.wake_mode == PET_WAKE_ON ? 2 : 3;
    bool doze_row = set_available(SET_DOZE);
    int y = doze_row ? 145 : 165;
    set_row(y, MODE_LABELS[pet_lang][m], ui.set_sel == SET_WAKE);
    if (doze_row) {
        char row[32];
        snprintf(row, sizeof row, PET_TR("Pisolino dopo: %d min", "Doze after: %d min"), ui.doze_min);
        set_row(y + 20, row, ui.set_sel == SET_DOZE);
    }
    hint(PET_TR("BOOT avanti PWR cambia", "BOOT next  PWR change"));
}

/* Settings page: screen language, speaker volume, update check. */
static void show_settings(void)
{
    ui.screen = SCR_STATS;
    open_overlay(PET_TR("IMPOSTAZIONI", "SETTINGS"));
    char text[160];
    int n = snprintf(text, sizeof text, "%s",
                     ui.pf.check_update
                         ? PET_TR("Gli aggiornamenti si\ncontrollano da soli\nogni giorno e\nall'accensione.",
                                  "Updates are checked\nby themselves every\nday and at power on.")
                         : "");
    if (ui.pf.version && ui.pf.version[0] && n >= 0 && n < (int)sizeof text)
        snprintf(text + n, sizeof text - n, PET_TR("%sVersione: %s", "%sVersion: %s"), n ? "\n\n" : "",
                 ui.pf.version);
    lv_obj_t *l = mk_label(ui.ov, FONT_S, text);
    lv_obj_set_pos(l, 6, 28);
    int rows = 1 + set_available(SET_VOLUME) + set_available(SET_UPDATE) + set_available(SET_SERVER) +
               set_available(SET_VOICE);
    int y = 165 - 20 * (rows - 1);
    char buf[40];
    set_row(y, PET_TR("Lingua: Italiano", "Language: English"), ui.set_sel == SET_LANG);
    y += 20;
    if (set_available(SET_VOLUME)) {
        snprintf(buf, sizeof buf, PET_TR("Volume: %d", "Volume: %d"), ui.volume);
        set_row(y, buf, ui.set_sel == SET_VOLUME);
        y += 20;
    }
    if (set_available(SET_UPDATE)) {
        static const char *const upd[PET_LANG_COUNT][4] = {
            {"Aggiornamenti: cerca", "Cerco aggiornamenti...", "Già aggiornato", "Controllo fallito"},
            {"Updates: check now", "Checking...", "Up to date", "Check failed"},
        };
        set_row(y, upd[pet_lang][ui.update_status & 3], ui.set_sel == SET_UPDATE);
        y += 20;
    }
    if (set_available(SET_SERVER)) {
        static const char *const srv[PET_LANG_COUNT][3] = {
            {"Server: XiaoZhi", "Server: Mac locale", "Server: Mac assente"},
            {"Server: XiaoZhi", "Server: local Mac", "Server: Mac not found"},
        };
        set_row(y, srv[pet_lang][ui.server >= 0 && ui.server <= 2 ? ui.server : 0], ui.set_sel == SET_SERVER);
        y += 20;
    }
    if (set_available(SET_VOICE)) {
        static const char *const names[PET_VOICE_COUNT] = PET_VOICE_NAMES;
        snprintf(buf, sizeof buf, PET_TR("Voce: %s", "Voice: %s"),
                 names[ui.voice >= 0 && ui.voice < PET_VOICE_COUNT ? ui.voice : 0]);
        set_row(y, buf, ui.set_sel == SET_VOICE);
    }
    hint(PET_TR("BOOT avanti PWR cambia", "BOOT next  PWR change"));
}

static void show_stats(void)
{
    if (!set_available(ui.set_sel)) ui.set_sel = SET_STATS;
    if (ui.set_sel == SET_LANG || ui.set_sel == SET_VOLUME || ui.set_sel == SET_UPDATE || ui.set_sel == SET_SERVER ||
        ui.set_sel == SET_VOICE) {
        show_settings();
        return;
    }
    if (ui.set_sel == SET_WAKE || ui.set_sel == SET_DOZE) { show_listening(); return; }
    if (ui.set_sel == SET_POWER) { show_power(); return; }
    if (ui.set_sel >= SET_HOLIDAY) { show_options(); return; }
    ui.screen = SCR_STATS;
    const pet_t *p = &ui.pet;
    open_overlay(PET_TR("STATO", "STATS"));
    int y = 26;
    stat_row(y, PET_TR("Cibo", "Food"), (int)p->fullness); y += 16;
    stat_row(y, PET_TR("Acqua", "Water"), (int)p->hydration); y += 16;
    stat_row(y, PET_TR("Fibre", "Fiber"), (int)p->fiber); y += 16;
    stat_row(y, PET_TR("Gioia", "Fun"), (int)p->happiness); y += 16;
    stat_row(y, PET_TR("Salute", "Health"), (int)p->health); y += 16;
    stat_row(y, PET_TR("Pancia", "Tummy"), (int)p->bowel); y += 18;
    char buf[64];
    snprintf(buf, sizeof buf, PET_TR("Cacche d'oro: %u\nIncidenti: %u  Malato: %s", "Golden poops: %u\nAccidents: %u  Sick: %s"), (unsigned)p->golden_poops,
             (unsigned)p->accidents, p->sick ? PET_TR("sì", "yes") : "no");
    lv_obj_t *l = mk_label(ui.ov, FONT_S, buf);
    lv_obj_set_pos(l, 6, y);
    hint(PET_TR("BOOT avanti", "BOOT next"));
}

static const char *gift_message(void)
{
    return ui.gift.message[0] ? ui.gift.message
                              : PET_TR("Un regalo per te! Prenditi cura di me: io mi prendo cura della tua cacca.",
                                       "A gift for you! Take care of me: I take care of your poop.");
}

/* Confirmation before something big: "No" is selected first, so a stray PWR
 * press changes nothing. */
static void show_confirm(void)
{
    ui.screen = SCR_CONFIRM;
    char buf[320];
    const char *title, *yes;
    switch (ui.confirm_what) {
    case SET_NEW_EGG:
        title = PET_TR("NUOVO UOVO?", "NEW EGG?");
        yes = PET_TR("Sì, nuovo uovo", "Yes, new egg");
        snprintf(buf, sizeof buf,
                 PET_TR("%s se ne va per sempre, con le sue cacche d'oro. Al suo posto arriva un uovo.\n\n"
                        "Il diario delle tue cacche resta.",
                        "%s goes away for good, with its golden poops. An egg takes its place.\n\n"
                        "The diary of your poops stays."),
                 ui.pet.name);
        break;
    case SET_HOLIDAY:
        title = ui.pet.holiday ? PET_TR("TORNO A CASA?", "COME HOME?") : PET_TR("VACANZA?", "HOLIDAY?");
        yes = ui.pet.holiday ? PET_TR("Sì, torna!", "Yes, come home!") : PET_TR("Sì, dalla nonna", "Yes, to grandma's");
        snprintf(buf, sizeof buf, "%s",
                 ui.pet.holiday ? PET_TR("La nonna mi ha viziato, ma sono pronto. Il tempo riparte.",
                                         "Grandma spoiled me, but I'm ready. Time starts again.")
                                : PET_TR("Il tempo si ferma finché non mi fai tornare. Il tuo diario funziona lo stesso.",
                                         "Time stands still until you bring me home. Your diary still works."));
        break;
    case SET_GIFT:
        title = PET_TR("INCARTO?", "WRAP IT?");
        yes = PET_TR("Sì, incarta", "Yes, wrap it");
        snprintf(buf, sizeof buf,
                 PET_TR("Uovo nuovo, diario vuoto, Wi-Fi dimenticato, poi mi spengo. Biglietto:\n\n\"%s\"%s%s",
                        "New egg, empty diary, Wi-Fi forgotten, then I switch off. The card:\n\n\"%s\"%s%s"),
                 gift_message(), ui.gift.from[0] ? "\n- " : "", ui.gift.from);
        break;
    case SET_SERVER: {
        bool to_local = ui.server == PET_SERVER_XIAOZHI;
        title = PET_TR("CAMBIO SERVER?", "SWITCH SERVER?");
        yes = to_local ? PET_TR("Sì, Mac locale", "Yes, local Mac") : PET_TR("Sì, XiaoZhi", "Yes, XiaoZhi");
        snprintf(buf, sizeof buf, "%s",
                 to_local ? PET_TR("Parlo col server sul Mac di casa e mi riavvio. Se non lo trovo, uso XiaoZhi.",
                                   "I talk to the server on the home Mac and restart. If I can't find it, XiaoZhi.")
                          : PET_TR("Torno a XiaoZhi (il cloud) e mi riavvio.", "Back to XiaoZhi (the cloud), and restart."));
        break;
    }
    default:
        title = PET_TR("RESET WI-FI?", "RESET WI-FI?");
        yes = PET_TR("Sì, reset Wi-Fi", "Yes, reset Wi-Fi");
        snprintf(buf, sizeof buf, "%s",
                 PET_TR("Dimentico la rete e mi riavvio. Poi col telefono collegati all'hotspot e scegli la nuova rete.",
                        "I forget the network and restart. Then join my hotspot with your phone and pick the new network."));
        break;
    }
    open_overlay(title);
    lv_obj_t *l = mk_label(ui.ov, FONT_S, buf);
    lv_obj_set_width(l, W - 12);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_pos(l, 6, 26);
    menu_row(140, 20, PET_TR("No, indietro", "No, go back"), NULL);
    menu_row(162, 20, yes, NULL);
    menu_highlight();
    hint(PET_TR("BOOT avanti  PWR ok", "BOOT next   PWR ok"));
}

/* The diary: the owner's poops, with the last week summed up, or the pet's.
 * The rows are in this order (ui.msel). */
enum { LOG_ADD, LOG_OLDER, LOG_WHOSE, LOG_BACK };
#define LOG_LINES 6

static void show_log(void)
{
    ui.screen = SCR_LOG;
    const pet_t *p = &ui.pet;
    open_overlay(ui.log_pet ? PET_TR("CACCHE PET", "PET'S POOPS") : PET_TR("TUO DIARIO", "YOUR DIARY"));
    int total = ui.log_pet ? p->log_count : pet_diary_count();
    if (ui.log_page * LOG_LINES >= total) ui.log_page = 0;
    char buf[64];
    if (!total) {
        lv_obj_t *l = mk_label(ui.ov, FONT_S, PET_TR("Ancora niente.\nIl meglio deve\nancora venire.", "Nothing yet.\nThe best is\nyet to come."));
        lv_obj_set_pos(l, 8, 40);
    } else {
        if (ui.log_pet) {
            snprintf(buf, sizeof buf, PET_TR("D'oro: %u  Incidenti: %u", "Golden: %u  Accidents: %u"),
                     (unsigned)p->golden_poops, (unsigned)p->accidents);
        } else {
            pet_diary_stats_t s;
            pet_diary_stats(now_s(), 7, &s);
            if (s.count) snprintf(buf, sizeof buf, PET_TR("7 giorni: %d, media T%d.%d", "7 days: %d, average T%d.%d"),
                                  s.count, s.avg_type_x10 / 10, s.avg_type_x10 % 10);
            else snprintf(buf, sizeof buf, "%s", PET_TR("7 giorni: nessuna", "7 days: none"));
        }
        lv_obj_t *l = mk_label(ui.ov, FONT_S, buf);
        lv_obj_set_pos(l, 6, 24);
    }
    for (int i = 0; i < LOG_LINES; i++) {
        int idx = ui.log_page * LOG_LINES + i;
        if (idx >= total) break;
        const pet_poop_t *pp = ui.log_pet ? pet_log_get(p, idx) : NULL;
        const pet_diary_entry_t *e = ui.log_pet ? NULL : pet_diary_get(idx);
        int64_t t = pp ? pp->time : (int64_t)e->time;
        char when[24] = "--/-- --:--";
        if (t >= PET_MIN_VALID_TIME) {
            int y, mo, d, h, m;
            pet_local_date(t, ui.pet.utc_offset_min, &y, &mo, &d, &h, &m);
            snprintf(when, sizeof when, "%02d/%02d %02d:%02d", d, mo, h, m);
        }
        char last[16] = "";
        if (pp) snprintf(last, sizeof last, "%s%s", pp->where == PET_POOP_FLOOR ? PET_TR("terra", "floor") : PET_TR("vaso", "potty"),
                         pp->golden ? " *" : "");
        else if (e->weight_hg) snprintf(last, sizeof last, "%d g", e->weight_hg * 100);
        snprintf(buf, sizeof buf, "%s  T%d %s", when, pp ? pp->bristol : e->bristol, last);
        lv_obj_t *l = mk_label(ui.ov, FONT_S, buf);
        lv_obj_set_pos(l, 6, 37 + i * 11);
    }
    menu_row(105, 19, PET_TR("Segna la mia", "Log mine"), NULL);
    snprintf(buf, sizeof buf, PET_TR("Più vecchie (%d/%d)", "Older (%d/%d)"), ui.log_page + 1,
             total ? (total + LOG_LINES - 1) / LOG_LINES : 1);
    menu_row(125, 19, buf, NULL);
    menu_row(145, 19, ui.log_pet ? PET_TR("Il tuo diario", "Your diary") : PET_TR("Cacche del pet", "Pet's poops"), NULL);
    menu_row(165, 19, PET_TR("Indietro", "Back"), NULL);
    menu_highlight();
    hint(PET_TR("BOOT avanti  PWR ok", "BOOT next   PWR ok"));
}

static void open_log(void)
{
    ui.msel = LOG_ADD;
    ui.log_page = 0;
    ui.log_pet = false;
    show_log();
}

static void draw_bristol_big(int type, int scale)
{
    gfx_clear(&big_img.g, GFX_WHITE);
    if (type >= 1 && type <= 7) gfx_sprite(&big_img.g, gfx_bristol[type], 0, 0, scale, false);
    gimg_changed(&big_img, NULL);
}

static const char *bristol_tip(int t)
{
    switch (t) {
    case 1: return PET_TR("Stitichezza. Acqua\ne fibre, subito!", "Constipated. Water\nand fiber, stat!");
    case 2: return PET_TR("Un po' bloccato.\nPiù acqua, grazie.", "A bit stuck. More\nwater please.");
    case 3: return PET_TR("Normale.\nBen fatto.", "Normal. Nicely\ndone.");
    case 4: return PET_TR("La cacca ideale.\nDa incorniciare!", "The ideal poop.\nFrame it!");
    case 5: return PET_TR("Molle. Servono\npiù fibre.", "Soft. Could use\nmore fiber.");
    case 6: return PET_TR("Pappetta. Bevi e\nvacci piano.", "Mushy. Hydrate and\ntake it easy.");
    default: return PET_TR("Liquida. Bevi tanto,\ndottore se continua.", "Liquid. Drink lots,\ndoctor if it lasts.");
    }
}

static void show_bristol_picker(void)
{
    ui.screen = SCR_BRISTOL;
    open_overlay(PET_TR("MIA CACCA", "MY POOP"));
    char buf[32];
    snprintf(buf, sizeof buf, PET_TR("Tipo %d", "Type %d"), ui.bristol);
    lv_obj_t *l = mk_label(ui.ov, FONT_L, buf);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 28);
    draw_bristol_big(ui.bristol, 3);
    lv_obj_t *im = lv_image_create(ui.ov);
    lv_image_set_src(im, &big_img.dsc);
    lv_obj_align(im, LV_ALIGN_TOP_MID, 4, 56);
    l = mk_label(ui.ov, FONT_S, pet_bristol_name(ui.bristol));
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 90);
    l = mk_label(ui.ov, FONT_S, bristol_tip(ui.bristol));
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 110);
    hint(PET_TR("BOOT avanti  PWR ok", "BOOT next   PWR ok"));
}

static void show_weight_picker(void)
{
    ui.screen = SCR_WEIGHT;
    open_overlay(PET_TR("QUANTA?", "HOW MUCH?"));
    char buf[32];
    snprintf(buf, sizeof buf, PET_TR("Tipo %d, %s", "Type %d, %s"), ui.bristol, pet_bristol_name(ui.bristol));
    lv_obj_t *l = mk_label(ui.ov, FONT_S, buf);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 28);
    snprintf(buf, sizeof buf, "%d g", ui.weight_hg * 100);
    l = mk_label(ui.ov, FONT_L, buf);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 48);
    /* a little pile: one poop per 100 g */
    gfx_clear(&big_img.g, GFX_WHITE);
    int w = gfx_sprite_w(gfx_poop_small);
    for (int i = 0; i < ui.weight_hg; i++) {
        int row = i / 5, col = i % 5;
        gfx_sprite(&big_img.g, gfx_poop_small, col * (w + 1) + (row ? w / 2 : 0), row ? 0 : 12, 1, i & 1);
    }
    gimg_changed(&big_img, NULL);
    lv_obj_t *im = lv_image_create(ui.ov);
    lv_image_set_src(im, &big_img.dsc);
    lv_obj_align(im, LV_ALIGN_TOP_MID, 0, 76);
    l = mk_label(ui.ov, FONT_S, PET_TR("Il tuo CaccaGotchi\nla mangerà. Gnam?", "Your CaccaGotchi\nwill eat it. Yum?"));
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 112);
    hint(PET_TR("BOOT +100 g  PWR segna", "BOOT +100 g  PWR log it"));
}

static void show_potty_result(const pet_result_t *r)
{
    ui.screen = SCR_RESULT;
    open_overlay(r->golden ? PET_TR("CACCA D'ORO!", "GOLDEN POOP!") : PET_TR("REFERTO", "POTTY REPORT"));
    char buf[48];
    snprintf(buf, sizeof buf, PET_TR("Bristol tipo %d", "Bristol type %d"), r->bristol);
    lv_obj_t *l = mk_label(ui.ov, FONT_S, buf);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 28);
    draw_bristol_big(r->bristol, 3);
    lv_obj_t *im = lv_image_create(ui.ov);
    lv_image_set_src(im, &big_img.dsc);
    lv_obj_align(im, LV_ALIGN_TOP_MID, 4, 44);
    l = mk_label(ui.ov, FONT_L, pet_bristol_name(r->bristol));
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 74);
    l = mk_label(ui.ov, FONT_S, r->msg);
    lv_obj_set_width(l, W - 16);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 100);
    if (r->golden) {
        snprintf(buf, sizeof buf, PET_TR("Cacche d'oro: %u", "Golden poops: %u"), (unsigned)ui.pet.golden_poops);
        l = mk_label(ui.ov, FONT_S, buf);
        lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 126);
        if (ui.pet.golden_poops == 5) {
            l = mk_label(ui.ov, FONT_S, PET_TR("Hai vinto la CORONA!", "You earned a CROWN!"));
            lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 142);
        }
    }
    hint(PET_TR("un tasto: indietro", "any button: back"));
}

static void show_gone(void)
{
    ui.screen = SCR_GONE;
    open_overlay(NULL);
    gfx_clear(&pet_img.g, GFX_WHITE);
    gfx_draw_pet(&pet_img.g, 36, 64, 0, FACE_HAPPY, false, 0, PET_STAGE_KID);
    gimg_changed(&pet_img, NULL);
    lv_obj_t *im = lv_image_create(ui.ov);
    lv_image_set_src(im, &pet_img.dsc);
    lv_obj_align(im, LV_ALIGN_TOP_MID, 0, 6);
    char buf[96];
    snprintf(buf, sizeof buf, PET_TR("%s è finito nello scarico a vivere coi pesciolini.", "%s went down the drain to live with the fishies."), ui.pet.name);
    lv_obj_t *l = mk_label(ui.ov, FONT_S, buf);
    lv_obj_set_width(l, W - 20);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 86);
    l = mk_label(ui.ov, FONT_S, PET_TR("Troppe cacche a terra,\npoche coccole.", "Too many poops on the\nfloor, too little care."));
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 124);
    hint(PET_TR("PWR: nuovo uovo", "PWR: new egg"));
}

/* What stays on the e-paper once the power is gone. */
static void show_off(bool battery)
{
    ui.screen = SCR_OFF;
    open_overlay(battery ? PET_TR("SCARICO!", "NO BATTERY") : PET_TR("SPENTO", "SWITCHED OFF"));
    gfx_clear(&pet_img.g, GFX_WHITE);
    if (ui.pet.stage == PET_STAGE_EGG) gfx_draw_egg(&pet_img.g, 36, 66, 0);
    else if (ui.pet.stage != PET_STAGE_GONE && !ui.pet.holiday)
        gfx_draw_pet(&pet_img.g, 36, 66, 0, FACE_SLEEP, false, 0, ui.pet.stage);
    gimg_changed(&pet_img, NULL);
    lv_obj_t *im = lv_image_create(ui.ov);
    lv_image_set_src(im, &pet_img.dsc);
    lv_obj_align(im, LV_ALIGN_TOP_MID, 0, 28);
    lv_obj_t *l = mk_label(ui.ov, FONT_S,
                           battery ? PET_TR("Mettimi in carica e\naccendimi con PWR.\n\nIntanto dormo: per me\nil tempo si ferma.",
                                            "Charge me, then switch\nme on with PWR.\n\nI sleep meanwhile: time\nstands still for me.")
                                   : PET_TR("Accendimi con PWR.\n\nIntanto dormo: per me\nil tempo si ferma.",
                                            "Switch me on with PWR.\n\nI sleep meanwhile: time\nstands still for me."));
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 116);
}

/* ---------------------------------------------------------------- gift */

#define OPENING_STEPS 6
#define OPENING_MS    700
#define HATCH_EGG_MS   6000 /* the egg shakes */
#define HATCH_HELLO_MS 7000 /* the baby says hello */
#define HATCH_WIFI_MS  7000 /* it says why the Wi-Fi setup is next */
#define WELCOME_MS     120000 /* how to talk to it, unless a button closes it */

static void show_gift(void)
{
    ui.screen = SCR_GIFT;
    open_overlay(NULL);
    int st = ui.opening;
    gfx_clear(&scene_img.g, GFX_WHITE);
    gfx_draw_parcel(&scene_img.g, 100, 112, st == 1 || st == 3 ? -1 : st == 2 || st == 4 ? 1 : 0, st >= 5 ? 14 : 0);
    if (st >= 5) gfx_draw_sparkles(&scene_img.g);
    gimg_changed(&scene_img, NULL);
    lv_obj_t *im = lv_image_create(ui.ov);
    lv_image_set_src(im, &scene_img.dsc);
    lv_obj_set_pos(im, 0, 26);
    lv_obj_t *l = mk_label(ui.ov, FONT_L, st ? (st >= 5 ? PET_TR("Oooh!", "Oooh!") : "...") : PET_TR("PER TE!", "FOR YOU!"));
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 8);
    /* also what it says while switched off in its box */
    l = mk_label(ui.ov, FONT_S, st ? "" : PET_TR("Accendimi (PWR), poi\npremi un tasto\nper scartarmi", "Switch me on (PWR),\nthen press a button\nto open me"));
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 162);
}

static void show_card(void)
{
    ui.screen = SCR_CARD;
    open_overlay(NULL);
    lv_obj_t *card = mk_box(ui.ov, 8, 8, W - 16, H - 32);
    lv_obj_set_style_border_width(card, 2, 0);
    lv_obj_set_style_border_color(card, lv_color_black(), 0);
    lv_obj_set_style_radius(card, 8, 0);
    /* a short message fits in the big letters */
    const char *msg = gift_message();
    lv_obj_t *l = mk_label(card, strlen(msg) <= 60 ? FONT_L : FONT_S, msg);
    lv_obj_set_width(l, W - 36);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_line_space(l, 4, 0);
    lv_obj_align(l, LV_ALIGN_CENTER, 0, ui.gift.from[0] ? -14 : 0);
    if (ui.gift.from[0]) {
        l = mk_label(card, FONT_S, ui.gift.from);
        lv_obj_align(l, LV_ALIGN_BOTTOM_RIGHT, -12, -12);
    }
    hint(PET_TR("un tasto: comincia", "any button: start"));
}

/* Everything of the giver's goes; the parcel is saved last, so that a power cut
 * on the way never leaves half a gift. */
static void wrap_gift(void)
{
    pet_init(&ui.pet, "Cacca", now_s(), rnd());
    save();
    pet_diary_clear();
    save_diary();
    ui.gift.wrapped = 1;
    ui.gift.greet = 0;
    save_gift();
    ui.opening = 0;
    show_gift();
    if (ui.pf.gift_wrapped) ui.pf.gift_wrapped();
}

/* ---------------------------------------------------------------- Wi-Fi setup */

/* About 30 characters make a 29x29 code (version 3): 4 px per module. */
#define QR_PX 116
/* A phone may drop out for a moment, and the hotspot closes when setup is done:
 * the code comes back only when no phone returns. */
#define SETUP_ALONE_MS 5000

static const char *setup_host(void)
{
    const char *host = strstr(ui.setup_url, "://");
    return host ? host + 3 : ui.setup_url;
}

/* Centered lines from y down. */
static void wifi_lines(const lv_font_t *font, int y, const char *text)
{
    lv_obj_t *l = mk_label(ui.ov, font, text);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_line_space(l, 3, 0);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, y);
}

/* A phone has joined, but its setup page may not have opened: after a join from
 * a code, iPhone opens it once its Wi-Fi settings are up, and Android when the
 * network is tapped there. */
static void show_wifi_sign_in(void)
{
    ui.setup = SETUP_SIGN_IN;
    ui.last_input_ms = ui.now_ms;
    open_overlay("WI-FI");
    wifi_lines(FONT_S, 34, PET_TR("Telefono collegato!\n\nNon si apre la pagina?\nSul telefono vai in",
                                  "Phone connected!\n\nNo page opened?\nOn your phone go to"));
    wifi_lines(FONT_L, 98, PET_TR("Impostazioni\nWi-Fi", "Settings\nWi-Fi"));
    char buf[96];
    snprintf(buf, sizeof buf, PET_TR("e tocca %s\n\nOppure apri %s", "and tap %s\n\nOr open %s"), ui.setup_ssid, setup_host());
    wifi_lines(FONT_S, 144, buf);
}

static void show_wifi_setup(void)
{
    ui.setup = SETUP_JOIN;
    if (ui.screen == SCR_ANIM) ui.anim = ANIM_NONE;
    ui.screen = SCR_NOTICE;
    ui.last_input_ms = ui.now_ms;
    open_overlay("WI-FI");
    lv_obj_t *l = mk_label(ui.ov, FONT_S, ui.setup_ssid);
    lv_obj_set_style_text_color(l, lv_color_white(), 0);
    lv_obj_align(l, LV_ALIGN_TOP_RIGHT, -6, 6);
    wifi_lines(FONT_S, 25, PET_TR("Inquadrami col telefono:", "Scan me with your phone:"));

    /* The hotspot's name has none of the characters a Wi-Fi code must escape. */
    char code[80];
    snprintf(code, sizeof code, "WIFI:T:nopass;S:%s;;", ui.setup_ssid);
    lv_obj_t *qr = lv_qrcode_create(ui.ov);
    lv_qrcode_set_size(qr, QR_PX);
    lv_qrcode_update(qr, code, (uint32_t)strlen(code));
    lv_obj_align(qr, LV_ALIGN_TOP_MID, 0, 46);

    /* on the hotspot, the phone can no longer look it up without leaving */
    wifi_lines(FONT_S, 173, PET_TR("Prima copia la password\ndel Wi-Fi di casa!", "First copy the password\nof your home Wi-Fi!"));
}

static void check_wifi_setup(void)
{
    if (ui.screen != SCR_NOTICE || !ui.setup || !ui.pf.setup_phones) return;
    int phones = ui.pf.setup_phones();
    if (phones) ui.setup_alone_ms = ui.now_ms; /* the hotspot is off: the screen stays as it is */
    if (ui.setup == SETUP_JOIN && phones > 0) show_wifi_sign_in();
    else if (ui.setup == SETUP_SIGN_IN && ui.now_ms - ui.setup_alone_ms > SETUP_ALONE_MS) show_wifi_setup();
}

/* ---------------------------------------------------------------- game */

static void game_labels(void)
{
    char buf[48];
    if (ui.round >= 5) return;
    snprintf(buf, sizeof buf, PET_TR("TURNO %d/5   VINTE %d", "ROUND %d/5   WINS %d"), ui.round + 1, ui.wins);
    lv_label_set_text(ui.top_left, buf);
    lv_label_set_text(ui.top_right, "");
    lv_label_set_text(ui.sel_label, ui.reveal ? (ui.guess == ui.dir ? PET_TR("Indovinato!", "Got it!") : PET_TR("No!", "Nope!"))
                                               : PET_TR("<BOOT  dove va?  PWR>", "<BOOT  which way?  PWR>"));
}

static void start_game(void)
{
    ui.screen = SCR_GAME;
    ui.round = ui.wins = 0;
    ui.reveal = false;
    hide_bubble();
    show_home_widgets(false);
    lv_obj_remove_flag(ui.sel_label, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(ui.attn, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_y(ui.sel_label, 176);
    game_labels();
    draw_scene();
}

static void start_anim(anim_t a, int arg, const pet_result_t *r);
static void note_acted(pet_action_t a, int arg, int arg2);

static void game_guess(int dir)
{
    if (ui.reveal) return;
    ui.guess = dir;
    ui.dir = (rnd() & 1) ? 1 : -1;
    if (ui.guess == ui.dir) ui.wins++;
    ui.reveal = true;
    ui.game_next = ui.now_ms + 1100;
    beep(ui.guess == ui.dir ? PET_BEEP_HAPPY : PET_BEEP_CLICK);
    game_labels();
    draw_scene();
}

static void game_tick(void)
{
    if (!ui.reveal || ui.now_ms < ui.game_next) return;
    ui.reveal = false;
    ui.round++;
    if (ui.round >= 5) {
        lv_obj_set_y(ui.sel_label, LABEL_Y);
        pet_result_t r = pet_do(&ui.pet, PET_ACT_PLAY, ui.wins, now_s());
        note_acted(PET_ACT_PLAY, ui.wins, 0);
        start_anim(ui.wins >= 3 ? ANIM_CHEER : ANIM_NO, 0, &r);
        return;
    }
    game_labels();
    draw_scene();
}

/* ---------------------------------------------------------------- animations */

/* Remember a menu action so pf.acted runs when its animation is over. */
static void note_acted(pet_action_t a, int arg, int arg2)
{
    if (ui.via_tool || !ui.pf.acted) return;
    ui.acted_pending = true;
    ui.acted_action = a;
    ui.acted_arg = arg;
    ui.acted_arg2 = arg2;
}

static void fire_acted(const pet_result_t *r)
{
    if (!ui.acted_pending) return;
    ui.acted_pending = false;
    ui.pf.acted(ui.acted_action, ui.acted_arg, ui.acted_arg2, r);
}

static void start_anim(anim_t a, int arg, const pet_result_t *r)
{
    close_overlay();
    hide_bubble();
    show_home_widgets(false);
    ui.screen = SCR_ANIM;
    ui.anim = a;
    ui.anim_arg = arg;
    ui.anim_step = 0;
    ui.anim_res = *r;
    switch (a) {
    case ANIM_POTTY: ui.anim_steps = 7; break;
    case ANIM_FLUSH: ui.anim_steps = 6; break;
    case ANIM_POTTY_FAIL: ui.anim_steps = 5; break;
    default: ui.anim_steps = 5; break;
    }
    ui.anim_next = ui.now_ms + ANIM_MS;
    lv_label_set_text(ui.sel_label, "");
    update_top();
    draw_scene();
    save();
}

static void end_anim(void)
{
    pet_result_t r = ui.anim_res;
    anim_t a = ui.anim;
    ui.anim = ANIM_NONE;
    ui.floor_override = -1;
    if (a == ANIM_POTTY && r.status == PET_OK && r.bristol) {
        beep(r.golden ? PET_BEEP_HAPPY : PET_BEEP_CLICK);
        show_potty_result(&r);
        fire_acted(&r);
        return;
    }
    go_home();
    if (r.msg) say(r.msg, 0);
    fire_acted(&r);
}

static void anim_tick(void)
{
    if (ui.now_ms < ui.anim_next) return;
    ui.anim_step++;
    ui.anim_next = ui.now_ms + ANIM_MS;
    if (ui.anim_step >= ui.anim_steps) {
        end_anim();
        return;
    }
    draw_scene();
}

static pet_result_t run_action(pet_action_t a, int arg, int arg2)
{
    int poops = ui.pet.floor_poops;
    pet_result_t r = pet_do2(&ui.pet, a, arg, arg2, now_s());
    anim_t an = ANIM_NO;
    note_acted(a, arg, arg2);
    if (r.status == PET_INVALID) {
        go_home();
        say(r.msg, 0);
        fire_acted(&r);
        return r;
    }
    if (r.status == PET_OK) {
        switch (a) {
        case PET_ACT_FEED: an = ANIM_EAT; break;
        case PET_ACT_DRINK: an = ANIM_DRINK; break;
        case PET_ACT_POTTY: an = ANIM_POTTY; break;
        case PET_ACT_FLUSH: an = ANIM_FLUSH; ui.floor_override = poops; break;
        case PET_ACT_MEDICINE: an = ANIM_MEDICINE; break;
        case PET_ACT_PLAY: an = ANIM_CHEER; break;
        case PET_ACT_LOG_POOP:
            save_diary();
            an = ui.pet.holiday || ui.pet.stage == PET_STAGE_EGG || ui.pet.stage == PET_STAGE_GONE ? ANIM_CHEER : ANIM_EAT_POOP;
            break;
        default: break;
        }
        beep(PET_BEEP_HAPPY);
    } else {
        an = a == PET_ACT_POTTY ? ANIM_POTTY_FAIL : ANIM_NO;
        beep(PET_BEEP_SAD);
    }
    start_anim(an, arg, &r);
    return r;
}

/* ---------------------------------------------------------------- navigation */

static void go_home(void)
{
    if (ui.screen == SCR_OFF) return; /* the power is about to go */
    if (ui.gift.wrapped) {
        show_gift();
        return;
    }
    close_overlay();
    ui.screen = ui.pet.stage == PET_STAGE_GONE ? SCR_GONE : SCR_HOME;
    if (ui.screen == SCR_GONE) {
        show_gone();
        return;
    }
    show_home_widgets(true);
    update_away();
    lv_obj_set_y(ui.sel_label, LABEL_Y);
    update_bar();
    update_top();
    draw_scene();
}

static void activate(int item)
{
    if (ui.pet.stage == PET_STAGE_EGG && item != ICON_STATS && item != ICON_LOG) {
        say(PET_TR("Shh... l'uovo sta\nper schiudersi!", "Shh... the egg is\nabout to hatch!"), 0);
        return;
    }
    if (ui.pet.holiday && item != ICON_STATS && item != ICON_LOG) {
        ui.confirm_what = SET_HOLIDAY;
        ui.confirm_home = true;
        ui.msel = 0;
        show_confirm();
        return;
    }
    switch (item) {
    case ICON_FEED: show_food(); break;
    case ICON_DRINK: run_action(PET_ACT_DRINK, 0, 0); break;
    case ICON_POTTY: run_action(PET_ACT_POTTY, 0, 0); break;
    case ICON_CLEAN: run_action(PET_ACT_FLUSH, 0, 0); break;
    case ICON_PLAY:
        if (ui.pet.asleep) {
            pet_result_t r = pet_do(&ui.pet, PET_ACT_PLAY, 0, now_s());
            note_acted(PET_ACT_PLAY, 0, 0);
            start_anim(ANIM_NO, 0, &r);
        } else {
            start_game();
        }
        break;
    case ICON_MEDICINE: run_action(PET_ACT_MEDICINE, 0, 0); break;
    case ICON_STATS:
        ui.set_sel = 0;
        /* re-read: the volume may have been changed by voice */
        if (ui.pf.load_volume) ui.volume = ui.pf.load_volume();
        if (ui.pf.load_server) ui.server = ui.pf.load_server();
        if (ui.pf.load_voice) ui.voice = ui.pf.load_voice(); /* may have been changed by voice */
        /* the last check's result is old news; a running one stays shown */
        if (ui.update_status != PET_UPDATE_CHECKING) ui.update_status = PET_UPDATE_IDLE;
        show_stats();
        break;
    case ICON_LOG: open_log(); break;
    default: break;
    }
}

static const char *event_text(pet_event_t e)
{
    static char buf[48];
    switch (e) {
    case PET_EV_HATCHED: return PET_TR("Ciao mondo!\nSono CaccaGotchi!", "Hello world!\nI'm CaccaGotchi!");
    case PET_EV_GREW: snprintf(buf, sizeof buf, PET_TR("Sono cresciuto!\nOra sono un %s.", "I grew!\nNow I'm a %s."), pet_stage_label((pet_stage_t)ui.pet.stage)); return buf;
    case PET_EV_NEEDS_POTTY: return PET_TR("Mi scappa!!", "I need to go!!");
    case PET_EV_ACCIDENT: return PET_TR("Ops... troppo tardi.", "Oops... too late.");
    case PET_EV_SICK: return PET_TR("Non mi sento\nmolto bene...", "I don't feel\nso good...");
    case PET_EV_HUNGRY: return PET_TR("Ho fame!", "I'm hungry!");
    case PET_EV_THIRSTY: return PET_TR("Acqua, per favore!", "Water please!");
    case PET_EV_BORED: return PET_TR("Mi annoio...\nGiochiamo?", "I'm bored...\nShall we play?");
    case PET_EV_BACK: {
        int h = (int)(pet_away_secs() / 3600);
        if (h < 48) snprintf(buf, sizeof buf, PET_TR("Rieccomi! Ho dormito\n%d ore.", "I'm back! I slept\n%d hours."), h);
        else snprintf(buf, sizeof buf, PET_TR("Rieccomi! Ho dormito\n%d giorni.", "I'm back! I slept\n%d days."), h / 24);
        return buf;
    }
    case PET_EV_FELL_ASLEEP: return PET_TR("Buonanotte...", "Good night...");
    case PET_EV_WOKE_UP: return PET_TR("Buongiorno!", "Good morning!");
    default: return NULL;
    }
}

static void handle_events(void)
{
    pet_event_t e;
    while ((e = pet_next_event(&ui.pet)) != PET_EV_NONE) {
        ui.dirty = true;
        if (e == PET_EV_GONE) {
            beep(PET_BEEP_SAD);
            save();
            if (ui.screen != SCR_ANIM) go_home();
            continue;
        }
        /* never while the pet sleeps (the platform also keeps quiet at night) */
        if ((e == PET_EV_NEEDS_POTTY || e == PET_EV_ACCIDENT || e == PET_EV_SICK || e == PET_EV_HUNGRY ||
             e == PET_EV_THIRSTY || e == PET_EV_BORED) && !ui.pet.asleep)
            beep(PET_BEEP_ATTENTION);
        if (e == PET_EV_HATCHED || e == PET_EV_GREW) beep(PET_BEEP_HAPPY);
        if (ui.screen == SCR_HOME) say(event_text(e), 3500);
    }
}

/* The battery, looked at every few seconds: a bubble and a sound when it gets
 * low, once at each level, and "Charge me!" in the top bar until charged. */
#define BATT_CHECK_MS 5000

static void check_battery(void)
{
    static const int levels[] = {15, 5};
    if (!ui.pf.battery || (int32_t)(ui.now_ms - ui.batt_next) < 0) return;
    ui.batt_next = ui.now_ms + BATT_CHECK_MS;
    int pct = 0;
    int state = ui.pf.battery(&pct);
    bool low = state == PET_BATT_DISCHARGING && pct <= levels[0];
    if (low != ui.batt_low) {
        ui.batt_low = low;
        ui.dirty = true;
    }
    if (!low) {
        ui.batt_warned = 0;
        return;
    }
    int level = pct <= levels[1] ? levels[1] : levels[0];
    if ((ui.batt_warned && level >= ui.batt_warned) || ui.screen != SCR_HOME || ui.bubble_until) return;
    ui.batt_warned = level;
    char buf[64];
    snprintf(buf, sizeof buf, PET_TR("Ho la batteria al %d%%!\nMi metti in carica?", "My battery is at %d%%!\nCharge me, please?"), pct);
    say(buf, 8000);
    beep(PET_BEEP_LOW_BATTERY);
}

/* Without Wi-Fi or a clock chip that knows the time, the clock may never be set:
 * after a minute the pet lives on from the time it last knew. Once the real time
 * arrives it continues from there. */
#define CLOCK_WAIT_MS 60000

static void check_hatching(void)
{
    if (!ui.hatching || (int32_t)(ui.now_ms - ui.hatch_next) < 0) return;
    if (ui.hatching == HATCH_EGG) {
        ui.hatching = HATCH_HELLO;
        ui.hatch_next = ui.now_ms + HATCH_HELLO_MS;
        pet_hatch(&ui.pet, now_s());
        save();
        return;
    }
    if (ui.hatching == HATCH_HELLO && (ui.waiting_notice[0] || ui.waiting_setup)) {
        ui.hatching = HATCH_WIFI;
        ui.hatch_next = ui.now_ms + HATCH_WIFI_MS;
        say(PET_TR("Per parlare mi\nserve il Wi-Fi.\nMe lo colleghi?", "I need Wi-Fi to\ntalk. Will you\nconnect me?"), HATCH_WIFI_MS);
        return;
    }
    ui.hatching = HATCH_NO;
    if (ui.waiting_setup) show_wifi_setup();
    else if (ui.waiting_notice[0]) pet_ui_notice(ui.waiting_notice);
    ui.waiting_setup = false;
    ui.waiting_notice[0] = '\0';
}

static void check_clock(void)
{
    if (clock_ok()) {
        if (ui.guessing_time) {
            ui.guessing_time = false;
            pet_clock_jumped();
        }
    } else if (!ui.guessing_time && ui.now_ms - ui.start_ms >= CLOCK_WAIT_MS && ui.pet.last_update >= PET_MIN_VALID_TIME) {
        ui.guess_from = ui.pet.last_update;
        ui.guess_ms = ui.now_ms;
        ui.guessing_time = true;
    }
}

/* ---------------------------------------------------------------- public */

void pet_ui_button(pet_button_t btn, pet_press_t press)
{
    if (ui.screen == SCR_OFF || ui.hatching) return;
    ui.last_input_ms = ui.now_ms;
    /* a button wakes the device (the platform clears dozing too) */
    if (ui.dozing) pet_ui_set_dozing(false);
    bool boot = btn == PET_BTN_BOOT, click = press == PET_PRESS_CLICK;
    if (!boot && !click) return; /* PWR long belongs to the firmware */
    beep(PET_BEEP_CLICK);

    switch (ui.screen) {
    case SCR_HOME:
        if (ui.bubble_until) hide_bubble();
        if (boot && click) {
            ui.sel = (ui.sel + 1) % ICON_COUNT;
            update_bar();
        } else if (boot) {
            /* hold BOOT on the home screen to talk */
            if (ui.pf.talk) ui.pf.talk();
            else say(PET_TR("Tieni premuto BOOT\nper parlarmi!", "Hold BOOT on the\ndevice to talk!"), 0);
        } else {
            activate(ui.sel);
        }
        break;
    case SCR_FOOD:
        if (boot && click) { ui.msel = (ui.msel + 1) % ui.ov_nrows; menu_highlight(); }
        else if (boot) go_home();
        else if (ui.msel == PET_FOOD_COUNT) go_home();
        else run_action(PET_ACT_FEED, ui.msel, 0);
        break;
    case SCR_LOG:
        if (boot && click) { ui.msel = (ui.msel + 1) % ui.ov_nrows; menu_highlight(); }
        else if (boot || ui.msel == LOG_BACK) go_home();
        else if (ui.msel == LOG_OLDER) { ui.log_page++; show_log(); }
        else if (ui.msel == LOG_WHOSE) { ui.log_pet = !ui.log_pet; ui.log_page = 0; show_log(); }
        else { ui.bristol = 4; show_bristol_picker(); }
        break;
    case SCR_BRISTOL:
        if (boot && click) { ui.bristol = ui.bristol % 7 + 1; show_bristol_picker(); }
        else if (boot) show_log();
        else { ui.weight_hg = 2; show_weight_picker(); }
        break;
    case SCR_WEIGHT:
        if (boot && click) { ui.weight_hg = ui.weight_hg % PET_POOP_MAX_HG + 1; show_weight_picker(); }
        else if (boot) show_bristol_picker();
        else run_action(PET_ACT_LOG_POOP, ui.bristol, ui.weight_hg);
        break;
    case SCR_GAME:
        game_guess(boot ? -1 : 1);
        break;
    case SCR_ANIM:
        end_anim();
        break;
    case SCR_GONE:
        if (!boot) pet_ui_new_egg();
        break;
    case SCR_STATS:
        if (boot && !click) { go_home(); break; }
        if (boot) { ui.set_sel = set_next(ui.set_sel); show_stats(); break; }
        switch (ui.set_sel) {
        case SET_STATS:
        case SET_POWER: break; /* stats and battery pages: nothing to change */
        case SET_UPDATE:
            if (ui.update_status == PET_UPDATE_CHECKING) break;
            ui.update_status = PET_UPDATE_CHECKING;
            show_stats();
            ui.pf.check_update(); /* may report back right away (simulator) */
            break;
        case SET_VOLUME:
            ui.volume = next_volume(ui.volume);
            ui.pf.save_volume(ui.volume);
            show_stats();
            break;
        case SET_WAKE:
            ui.wake_mode = next_wake_mode(ui.wake_mode);
            if (ui.pf.save_wake_mode) ui.pf.save_wake_mode(ui.wake_mode);
            show_stats();
            break;
        case SET_DOZE:
            ui.doze_min = next_doze_min(ui.doze_min);
            if (ui.pf.save_doze_min) ui.pf.save_doze_min(ui.doze_min);
            show_stats();
            break;
        case SET_VOICE:
            ui.voice = (ui.voice + 1) % PET_VOICE_COUNT;
            ui.pf.save_voice(ui.voice);
            show_stats();
            break;
        case SET_SERVER:
        case SET_HOLIDAY:
        case SET_NEW_EGG:
        case SET_GIFT:
        case SET_WIFI:
            ui.confirm_what = ui.set_sel;
            ui.confirm_home = false;
            ui.msel = 0;
            show_confirm();
            break;
        default:
            pet_lang = (pet_lang_t)((pet_lang + 1) % PET_LANG_COUNT);
            if (ui.pf.save_lang) ui.pf.save_lang((int)pet_lang);
            update_bar();
            show_stats();
            break;
        }
        break;
    case SCR_CONFIRM:
        if (boot && click) { ui.msel = (ui.msel + 1) % ui.ov_nrows; menu_highlight(); break; }
        if (boot || ui.msel == 0) {
            if (ui.confirm_home) go_home();
            else show_stats();
            break;
        }
        if (ui.confirm_what == SET_NEW_EGG) {
            pet_ui_new_egg();
        } else if (ui.confirm_what == SET_SERVER) {
            save(); /* the device restarts */
            int to = ui.server == PET_SERVER_XIAOZHI ? PET_SERVER_LOCAL : PET_SERVER_XIAOZHI;
            close_overlay();
            ui.screen = SCR_HOME;
            ui.pf.save_server(to);
        } else if (ui.confirm_what == SET_HOLIDAY) {
            pet_ui_set_holiday(!ui.pet.holiday);
        } else if (ui.confirm_what == SET_GIFT) {
            wrap_gift();
        } else {
            save(); /* the pet stays: keep it as it is now */
            close_overlay();
            ui.screen = SCR_HOME;
            ui.pf.reset_wifi();
        }
        break;
    case SCR_GIFT:
        if (!ui.opening) {
            ui.opening = 1;
            ui.opening_next = ui.now_ms + OPENING_MS;
            show_gift();
        }
        break;
    case SCR_CARD:
        ui.gift.wrapped = 0;
        ui.gift.greet = 1;
        save_gift();
        pet_ui_new_egg(); /* laid now, not when it was wrapped */
        say(PET_TR("Un uovo!\nSi muove...", "An egg!\nIt's moving..."), HATCH_EGG_MS);
        ui.hatching = HATCH_EGG;
        ui.hatch_next = ui.now_ms + HATCH_EGG_MS;
        break;
    case SCR_WELCOME:
        go_home();
        if (boot && !click && ui.pf.talk) ui.pf.talk(); /* as it says */
        break;
    case SCR_RESULT:
    default:
        go_home();
        break;
    }
}

/* Battery: after QUIET_AFTER_MS with no buttons, no talking, no speech bubble and
 * no menu open, the idle animation slows to one frame every QUIET_FRAME_MS. Any of
 * those brings the normal pace back at once, and events still draw right away. */
#define QUIET_AFTER_MS 120000
#define QUIET_FRAME_MS 20000
/* The mouth while it speaks: a partial e-paper refresh takes ~0.6 s. */
#define TALK_FRAME_MS 900

static uint32_t last_active_ms;
static bool quiet_now;

/* Checked again here, not only at the last tick: a button press or a bubble
 * since then ends the quiet at once. */
bool pet_ui_quiet(void)
{
    return quiet_now && ui.screen == SCR_HOME && !ui.status[0] && !ui.bubble_until &&
           ui.now_ms - ui.last_input_ms >= QUIET_AFTER_MS;
}

/* What the home screen shows, apart from the idle animation: while dozing it is
 * redrawn only when this changes. */
static uint32_t visible_sig(void)
{
    const pet_t *p = &ui.pet;
    uint32_t s = p->stage;
    s = s * 31u + (uint32_t)pet_mood(p);
    s = s * 31u + p->floor_poops;
    s = s * 31u + p->asleep;
    s = s * 31u + p->holiday;
    s = s * 31u + ui.batt_low;
    s = s * 31u + needs_attention();
    s = s * 31u + (p->golden_poops >= 5);
    s = s * 31u + is_night();
    s = s * 31u + pet_age_days(p, now_s());
    s = s * 31u + (uint32_t)pet_lang;
    /* the battery icon: its state and its quarters (not the % itself) */
    int pct = 0;
    int batt = ui.pf.battery ? ui.pf.battery(&pct) : PET_BATT_NONE;
    s = s * 31u + (uint32_t)batt;
    s = s * 31u + (uint32_t)batt_quarters(batt, pct);
    return s;
}

void pet_ui_set_dozing(bool dozing)
{
    if (ui.dozing == dozing) return;
    ui.dozing = dozing;
    ui.dirty = true; /* the clock or "Zzz" in the top bar */
    if (!dozing) ui.next_frame_ms = ui.now_ms; /* the animation resumes at once */
}

bool pet_ui_dozing(void) { return ui.dozing; }

int pet_ui_screen_kind(void)
{
    switch (ui.screen) {
    case SCR_HOME:
    case SCR_ANIM: return 0;
    case SCR_GAME: return 1;
    case SCR_GIFT:
        if (ui.opening) return 0; /* no full refresh between its frames */
        return 2;
    default: return 2;
    }
}

void pet_ui_tick(uint32_t ms)
{
    ui.now_ms = ms;
    if (!ui.started) {
        ui.started = true;
        ui.start_ms = ms;
    }
    if (ui.screen == SCR_OFF) return;
    if (ui.gift.wrapped) { /* the egg inside waits */
        if (ui.screen == SCR_GIFT && ui.opening && (int32_t)(ms - ui.opening_next) >= 0) {
            ui.opening_next = ms + OPENING_MS;
            if (++ui.opening < OPENING_STEPS) show_gift();
            else show_card();
        }
        return;
    }
    check_clock();
    check_battery();
    int64_t t = now_s();
    if (ui.pf.utc_offset_min) ui.pet.utc_offset_min = (int16_t)ui.pf.utc_offset_min();
    check_hatching();
    check_wifi_setup();
    /* never hatch behind the Wi-Fi setup or another notice: the two minutes
     * start again once it is gone */
    if (ui.pet.stage == PET_STAGE_EGG && ui.screen == SCR_NOTICE) ui.pet.born = t;
    pet_update(&ui.pet, t);
    handle_events();

    if (ui.bubble_until && ms >= ui.bubble_until) hide_bubble();

    switch (ui.screen) {
    case SCR_ANIM: anim_tick(); break;
    case SCR_GAME:
        game_tick();
        if (ui.screen == SCR_GAME && ms - ui.last_input_ms > MENU_IDLE_MS) go_home();
        break;
    case SCR_HOME: break;
    case SCR_WELCOME:
        if (ms - ui.last_input_ms > WELCOME_MS) go_home();
        break;
    default:
        if (ms - ui.last_input_ms > MENU_IDLE_MS && ui.screen != SCR_GONE && ui.screen != SCR_NOTICE) go_home();
        break;
    }

    uint32_t period = ui.pf.idle_frame_ms ? ui.pf.idle_frame_ms : 1000;
    if ((ui.speaking || ui.hatching) && ui.screen == SCR_HOME) period = TALK_FRAME_MS;
    bool active = ui.screen != SCR_HOME || ui.status[0] || ui.bubble_until || !last_active_ms;
    if (active) last_active_ms = ms ? ms : 1;
    /* Quiet QUIET_AFTER_MS after the last activity or button, not after both
     * in turn (counting the button as activity made it ~4 min). */
    uint32_t quiet_for = ms - last_active_ms;
    if (ms - ui.last_input_ms < quiet_for) quiet_for = ms - ui.last_input_ms;
    quiet_now = quiet_for >= QUIET_AFTER_MS;
    if (quiet_now && period < QUIET_FRAME_MS) period = QUIET_FRAME_MS;
    else if ((int32_t)(ui.next_frame_ms - ms) > (int32_t)period) ui.next_frame_ms = ms; /* woke up */
    if (ui.dozing && ui.screen == SCR_HOME) {
        /* battery: no idle animation while the device dozes; draw only when
         * something the owner would see has changed */
        ui.next_frame_ms = ms + period;
        if (visible_sig() != ui.shown_sig) ui.dirty = true;
    } else if ((int32_t)(ms - ui.next_frame_ms) >= 0) {
        ui.next_frame_ms = ms + period;
        ui.frame++;
        if (ui.screen == SCR_HOME) ui.dirty = true;
    }
    if (ui.dirty && ui.screen == SCR_HOME) {
        update_top();
        update_label();
        draw_scene();
        ui.shown_sig = visible_sig();
    }
    ui.dirty = false;
    if (ms - ui.last_save_ms > SAVE_EVERY_MS) save();
}

pet_result_t pet_ui_do(pet_action_t action, int arg, int arg2)
{
    if (ui.gift.wrapped || ui.screen == SCR_OFF) {
        pet_result_t r = {PET_INVALID, 0, false, ""};
        return r;
    }
    ui.acted_pending = false; /* a voice command replaces a pending menu reaction */
    if (action == PET_ACT_PLAY) {
        pet_result_t r = pet_do(&ui.pet, PET_ACT_PLAY, arg, now_s());
        start_anim(r.status == PET_OK ? ANIM_CHEER : ANIM_NO, 0, &r);
        return r;
    }
    ui.via_tool = true;
    pet_result_t r = run_action(action, arg, arg2);
    ui.via_tool = false;
    return r;
}

void pet_ui_say(const char *text, uint32_t ms)
{
    if (ui.gift.wrapped || ui.screen == SCR_OFF) return;
    if (ui.screen == SCR_GAME) return; /* it would cover the game */
    /* menus and pages stay open: the bubble waits behind them */
    if (ui.screen == SCR_ANIM || ui.screen == SCR_NOTICE) go_home();
    say(text, ms);
}

void pet_ui_notice(const char *text)
{
    if (ui.screen == SCR_OFF) return;
    if (ui.gift.wrapped || ui.hatching) { /* after the parcel, the card and the hatching */
        snprintf(ui.waiting_notice, sizeof ui.waiting_notice, "%s", text ? text : "");
        utf8_trim(ui.waiting_notice);
        ui.waiting_setup = false;
        return;
    }
    if (!text || !*text) {
        if (ui.screen == SCR_NOTICE) go_home();
        return;
    }
    if (ui.screen == SCR_ANIM) ui.anim = ANIM_NONE;
    ui.screen = SCR_NOTICE;
    ui.setup = SETUP_NO;
    ui.last_input_ms = ui.now_ms;
    open_overlay("CACCAGOTCHI");
    lv_obj_t *l = mk_label(ui.ov, FONT_S, text);
    lv_obj_set_width(l, W - 12);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_pos(l, 6, 28);
}

void pet_ui_wifi_setup(const char *ssid, const char *url)
{
    if (ui.screen == SCR_OFF) return;
    snprintf(ui.setup_ssid, sizeof ui.setup_ssid, "%s", ssid);
    snprintf(ui.setup_url, sizeof ui.setup_url, "%s", url);
    if (ui.gift.wrapped || ui.hatching) { /* as for a notice */
        ui.waiting_setup = true;
        return;
    }
    show_wifi_setup();
}

void pet_ui_set_status(const char *text)
{
    snprintf(ui.status, sizeof ui.status, "%s", text ? text : "");
    utf8_trim(ui.status);
    if (ui.screen == SCR_HOME) update_top();
}

void pet_ui_set_emotion(const char *emotion)
{
    /* the names XiaoZhi's server uses */
    static const struct { const char *name; gfx_face_t face; } faces[] = {
        {"happy", FACE_HAPPY},       {"laughing", FACE_LAUGH},   {"funny", FACE_LAUGH},
        {"sad", FACE_SAD},           {"angry", FACE_ANGRY},      {"crying", FACE_CRY},
        {"loving", FACE_LOVE},       {"kissy", FACE_LOVE},       {"embarrassed", FACE_URGENT},
        {"surprised", FACE_SURPRISED}, {"shocked", FACE_SURPRISED}, {"thinking", FACE_THINK},
        {"confused", FACE_THINK},    {"winking", FACE_WINK},     {"cool", FACE_COOL},
        {"confident", FACE_COOL},    {"relaxed", FACE_PROUD},    {"delicious", FACE_EAT_CLOSED},
        {"sleepy", FACE_SLEEPY},     {"silly", FACE_BLEH},
    };
    gfx_face_t f = FACE_AUTO;
    for (size_t i = 0; emotion && i < sizeof faces / sizeof faces[0]; i++)
        if (strcmp(emotion, faces[i].name) == 0) f = faces[i].face;
    if (f != ui.emotion) ui.dirty = true;
    ui.emotion = f;
}

void pet_ui_set_talking(bool talking)
{
    if (talking == ui.talking) return;
    ui.talking = talking;
    ui.dirty = true;
}

void pet_ui_set_speaking(bool speaking)
{
    if (speaking == ui.speaking) return;
    ui.speaking = speaking;
    ui.dirty = true;
    ui.next_frame_ms = ui.now_ms;
}

void pet_ui_set_holiday(bool on)
{
    if (ui.gift.wrapped || ui.pet.stage == PET_STAGE_GONE || on == (bool)ui.pet.holiday) return;
    pet_set_holiday(&ui.pet, on, now_s());
    save();
    ui.sel = 0;
    go_home();
    if (!on) say(PET_TR("Sono tornato! La nonna\nmi ha riempito di\nlasagne.", "I'm home! Grandma\nstuffed me with\nlasagne."), 5000);
}

void pet_ui_clock_jumped(void) { pet_clock_jumped(); }

void pet_ui_power_off(bool battery)
{
    if (ui.gift.wrapped) return; /* the parcel is the picture to leave */
    save();
    show_off(battery);
}

void pet_ui_gift_set(const char *message, const char *from)
{
    snprintf(ui.gift.message, sizeof ui.gift.message, "%s", message ? message : "");
    snprintf(ui.gift.from, sizeof ui.gift.from, "%s", from ? from : "");
    utf8_trim(ui.gift.message);
    utf8_trim(ui.gift.from);
    save_gift();
    /* dictated while looking at the old text */
    if (ui.screen == SCR_CONFIRM && ui.confirm_what == SET_GIFT) show_confirm();
}

bool pet_ui_welcome_due(void)
{
    return ui.gift.greet && !ui.gift.wrapped && !ui.hatching && ui.screen != SCR_OFF && ui.pet.stage != PET_STAGE_GONE;
}

void pet_ui_welcome(void)
{
    if (!pet_ui_welcome_due()) return;
    ui.gift.greet = 0;
    save_gift();
    ui.screen = SCR_WELCOME;
    ui.last_input_ms = ui.now_ms;
    open_overlay(PET_TR("PARLIAMO!", "LET'S TALK!"));
    lv_obj_t *l = mk_label(ui.ov, FONT_S,
                           ui.wake_mode == PET_WAKE_OFF
                               ? PET_TR("Ora ti sento e parlo!\n\nTieni premuto BOOT e\nraccontami qualcosa.\n\n"
                                        "Prova con:\n\"Come stai?\"\n\"Ho fatto la cacca!\"",
                                        "Now I hear you and\nI can talk!\n\nHold BOOT and tell me\nsomething.\n\n"
                                        "Try:\n\"How are you?\"\n\"I did a poop!\"")
                               : PET_TR("Ora ti sento e parlo!\n\nDi' \"Ciao CaccaGotchi\"\noppure tieni premuto\nBOOT, e raccontami\n"
                                        "qualcosa.\n\nProva con:\n\"Come stai?\"\n\"Ho fatto la cacca!\"",
                                        "Now I hear you and\nI can talk!\n\nSay \"Ciao CaccaGotchi\"\nor hold BOOT, and tell\n"
                                        "me something.\n\nTry:\n\"How are you?\"\n\"I did a poop!\""));
    lv_obj_set_style_text_line_space(l, 3, 0);
    lv_obj_set_pos(l, 8, 32);
    hint(PET_TR("un tasto: ok", "any button: ok"));
}

bool pet_ui_gift_active(void) { return ui.gift.wrapped; }

void pet_ui_update_status(int status)
{
    ui.update_status = status;
    if (ui.screen == SCR_STATS && ui.set_sel == SET_UPDATE) show_stats();
}

void pet_ui_new_egg(void)
{
    pet_init(&ui.pet, "Cacca", now_s(), rnd());
    if (ui.pf.utc_offset_min) ui.pet.utc_offset_min = (int16_t)ui.pf.utc_offset_min();
    save();
    ui.sel = 0;
    go_home();
    say(PET_TR("Un uovo nuovo!", "A new egg!"), 0);
}

pet_t *pet_ui_pet(void) { return &ui.pet; }

void pet_ui_save(void) { save(); }

void pet_ui_create(lv_obj_t *parent, const pet_platform_t *platform)
{
    memset(&ui, 0, sizeof(ui));
    ui.pf = *platform;
    ui.floor_override = -1;
    int wake = ui.pf.load_wake_mode ? ui.pf.load_wake_mode() : -1;
    ui.wake_mode = pet_wake_mode_normalize(wake);
    int doze = ui.pf.load_doze_min ? ui.pf.load_doze_min() : -1;
    ui.doze_min = doze > 0 ? doze : PET_DOZE_DEFAULT_MIN;
    int lang = ui.pf.load_lang ? ui.pf.load_lang() : -1;
    pet_lang = lang >= 0 && lang < PET_LANG_COUNT ? (pet_lang_t)lang : PET_LANG_IT;

    ui.emotion = FACE_AUTO;
    pet_diary_clear();
    size_t n = ui.pf.load ? ui.pf.load("diary", save_buf, sizeof save_buf) : 0;
    if (n) pet_diary_load(save_buf, n);
    n = ui.pf.load ? ui.pf.load("gift", save_buf, sizeof save_buf) : 0;
    if (n) pet_unpack(KIND_GIFT, save_buf, n, &ui.gift, sizeof ui.gift);
    n = ui.pf.load ? ui.pf.load("pet2", save_buf, sizeof save_buf) : 0;
    if (!n || !pet_load(&ui.pet, save_buf, n)) {
        /* first start of this version: the pet of releases up to 0.8 */
        n = ui.pf.load ? ui.pf.load("pet", save_buf, sizeof save_buf) : 0;
        if (n && pet_load(&ui.pet, save_buf, n)) {
            save_diary();
            save();
        } else {
            pet_init(&ui.pet, "Cacca", now_s(), rnd());
        }
    }

    /* images */
    gimg_init(&scene_img, scene_mem, GFX_SCENE_W, GFX_SCENE_H, false);
    for (int i = 0; i < ICON_COUNT; i++) {
        for (int inv = 0; inv < 2; inv++) {
            gimg_init(&icon_img[i][inv], icon_mem[i][inv], 16, 16, inv);
            gfx_sprite(&icon_img[i][inv].g, gfx_icons[i], 0, 0, 1, false);
        }
    }
    gimg_init(&big_img, big_mem, 96, 24, false);
    gimg_init(&pet_img, pet_mem, 72, 72, false);
    for (int i = 0; i < 3; i++) {
        gimg_init(&item_img[i], item_mem[i], 24, 20, false);
        gfx_draw_item(&item_img[i].g, ITEM_MEAL + i, 0, 19);
    }

    ui.root = mk_box(parent, 0, 0, W, H);

    lv_obj_t *top = mk_box(ui.root, 0, 0, W, TOP_H);
    ui.top_left = mk_label(top, FONT_S, "");
    lv_obj_align(ui.top_left, LV_ALIGN_LEFT_MID, 3, 0);
    ui.top_right = mk_label(top, FONT_S, "");
    lv_obj_align(ui.top_right, LV_ALIGN_RIGHT_MID, -3, 0);
    /* the name and age (or status) stop short of the "!" box */
    lv_obj_set_width(ui.top_left, 114);
    lv_label_set_long_mode(ui.top_left, LV_LABEL_LONG_CLIP);
    ui.batt = mk_box(top, 137, 4, 16, 8);
    lv_obj_t *body = mk_box(ui.batt, 0, 0, 14, 8);
    lv_obj_set_style_border_width(body, 1, 0);
    lv_obj_set_style_border_color(body, lv_color_black(), 0);
    lv_obj_t *tip = mk_box(ui.batt, 14, 2, 2, 4);
    lv_obj_set_style_bg_color(tip, lv_color_black(), 0);
    ui.batt_fill = mk_box(ui.batt, 2, 2, 9, 4);
    lv_obj_set_style_bg_color(ui.batt_fill, lv_color_black(), 0);
    lv_obj_add_flag(ui.batt, LV_OBJ_FLAG_HIDDEN);
    ui.attn = mk_box(top, 120, 2, 12, 12);
    lv_obj_set_style_bg_color(ui.attn, lv_color_black(), 0);
    lv_obj_set_style_radius(ui.attn, 2, 0);
    lv_obj_t *ex = mk_label(ui.attn, FONT_S, "!");
    lv_obj_set_style_text_color(ex, lv_color_white(), 0);
    lv_obj_center(ex);
    lv_obj_t *line = mk_box(ui.root, 0, TOP_H, W, 1);
    lv_obj_set_style_bg_color(line, lv_color_black(), 0);

    ui.scene = lv_image_create(ui.root);
    lv_obj_set_pos(ui.scene, 0, SCENE_Y);
    lv_image_set_src(ui.scene, &scene_img.dsc);

    ui.bubble = mk_box(ui.root, 0, 0, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_border_width(ui.bubble, 2, 0);
    lv_obj_set_style_border_color(ui.bubble, lv_color_black(), 0);
    lv_obj_set_style_radius(ui.bubble, 6, 0);
    lv_obj_set_style_pad_all(ui.bubble, 5, 0);
    lv_obj_set_style_max_width(ui.bubble, 150, 0);
    ui.bubble_label = mk_label(ui.bubble, FONT_S, "");
    lv_obj_set_style_max_width(ui.bubble_label, 140, 0);
    lv_label_set_long_mode(ui.bubble_label, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_align(ui.bubble, LV_ALIGN_TOP_RIGHT, -4, SCENE_Y + 4);
    lv_obj_add_flag(ui.bubble, LV_OBJ_FLAG_HIDDEN);

    ui.away = mk_box(ui.root, 7, SCENE_Y + 46, 186, 62);
    lv_obj_set_style_border_width(ui.away, 2, 0);
    lv_obj_set_style_border_color(ui.away, lv_color_black(), 0);
    ui.away_label = mk_label(ui.away, FONT_S, "");
    lv_obj_set_style_text_align(ui.away_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_line_space(ui.away_label, 3, 0);
    lv_obj_center(ui.away_label);
    lv_obj_add_flag(ui.away, LV_OBJ_FLAG_HIDDEN);

    ui.sel_label = mk_label(ui.root, FONT_S, "");
    lv_obj_set_width(ui.sel_label, W);
    lv_obj_set_style_text_align(ui.sel_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(ui.sel_label, 0, LABEL_Y);

    lv_obj_t *line2 = mk_box(ui.root, 0, BAR_Y - 2, W, 2);
    lv_obj_set_style_bg_color(line2, lv_color_black(), 0);
    for (int i = 0; i < ICON_COUNT; i++) {
        ui.cells[i] = mk_box(ui.root, i * 25, BAR_Y + 3, 25, 28);
        lv_obj_set_style_radius(ui.cells[i], 3, 0);
        ui.icons[i] = lv_image_create(ui.cells[i]);
        lv_obj_center(ui.icons[i]);
    }

    go_home();
    if (ui.pet.stage == PET_STAGE_EGG && !ui.gift.wrapped) say(PET_TR("Un uovo! Fagli\ncompagnia un po'.", "An egg! Keep it\ncompany a moment."), 4000);
}
