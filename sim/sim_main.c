/*
 * CaccaGotchi simulator host.
 *
 * Web (Emscripten): runs the pet UI in the browser. JavaScript draws the
 * 200x200 1-bit framebuffer on a canvas and calls the exported sim_* functions
 * for the BOOT/PWR buttons and the developer controls (time speed, skip).
 *
 * Native: a headless smoke test. `caccagotchi out.pbm "b p b P ..."` presses
 * buttons (b/p = BOOT/PWR click, B/P = long, w = wait 1 s, h = skip 1 h, d = log
 * an owner's poop, s = start/stop speaking, {happy} = an emotion of the AI, t = the
 * voice says something, c = it writes a gift card, W = online after a gift, n/N = a system notice comes /
 * goes, q = the Wi-Fi setup screen, j = a phone on its hotspot, z = doze on/off,
 * k = conversation on/off, f = Wi-Fi lost / back, o/O = power off / battery empty) and writes the final screen as a PBM
 * image.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "lvgl.h"
#include "pet_ui.h"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <emscripten/html5.h>
#else
#define EMSCRIPTEN_KEEPALIVE
#endif

#define W 200
#define H 200

static uint16_t draw_buf[W * H];
static uint8_t mono[W * H]; /* 1 = black, read by JavaScript */
static int frame_dirty;

static double real_ms(void);
static double epoch_ms(void);

/* virtual clock: wall clock + offset, advancing `speed` times faster */
static double v_epoch_ms, last_real_ms, speed = 1.0;

static void clock_advance(void)
{
    double r = real_ms();
    v_epoch_ms += (r - last_real_ms) * speed;
    last_real_ms = r;
}

static int64_t plat_now(void)
{
    clock_advance();
    return (int64_t)(v_epoch_ms / 1000.0);
}

static uint32_t plat_random(void) { return (uint32_t)rand() * 2654435761u ^ (uint32_t)real_ms(); }

static uint32_t tick_cb(void) { return (uint32_t)real_ms(); }

static void flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    const uint16_t *src = (const uint16_t *)px_map;
    for (int y = area->y1; y <= area->y2; y++)
        for (int x = area->x1; x <= area->x2; x++)
            /* same rule as the board's driver (custom_lcd_display.cc) */
            mono[y * W + x] = (*src++ < 0x7fff) ? 1 : 0;
    frame_dirty = 1;
    lv_display_flush_ready(disp);
}

#ifdef __EMSCRIPTEN__

static double real_ms(void) { return emscripten_get_now(); }
static double epoch_ms(void) { return emscripten_date_now(); }

EM_JS(int, js_utc_offset, (void), { return -new Date().getTimezoneOffset(); });

EM_JS(int, js_load, (const char *key, void *buf, int len), {
    const s = localStorage.getItem("caccagotchi." + UTF8ToString(key));
    if (!s) return 0;
    const bin = atob(s);
    if (bin.length > len) return 0;
    for (let i = 0; i < bin.length; i++) HEAPU8[buf + i] = bin.charCodeAt(i);
    return bin.length;
});

EM_JS(void, js_save, (const char *key, const void *buf, int len), {
    let bin = "";
    for (let i = 0; i < len; i++) bin += String.fromCharCode(HEAPU8[buf + i]);
    localStorage.setItem("caccagotchi." + UTF8ToString(key), btoa(bin));
    if (Module.onSave) Module.onSave();
});

EM_JS(void, js_beep, (int kind), { if (Module.onBeep) Module.onBeep(kind); });

EM_JS(double, js_time_offset, (void), {
    return parseFloat(localStorage.getItem("caccagotchi.timeOffset") || "0");
});

EM_JS(void, js_store_time_offset, (double off), {
    localStorage.setItem("caccagotchi.timeOffset", String(off));
});

static int plat_utc_offset(void) { return js_utc_offset(); }
static size_t plat_load(const char *key, void *buf, size_t len) { return (size_t)js_load(key, buf, (int)len); }
static void plat_save(const char *key, const void *buf, size_t len)
{
    js_save(key, buf, (int)len);
    js_store_time_offset(v_epoch_ms - epoch_ms());
}
static void plat_beep(pet_beep_t k) { js_beep((int)k); }

EM_JS(int, js_load_lang, (void), {
    const s = localStorage.getItem("caccagotchi.lang");
    return s === null ? -1 : parseInt(s, 10);
});
EM_JS(void, js_save_lang, (int lang), { localStorage.setItem("caccagotchi.lang", String(lang)); });
static int plat_load_lang(void) { return js_load_lang(); }
static void plat_save_lang(int lang) { js_save_lang(lang); }

#else

static double fake_ms; /* advanced by the script */
static double real_ms(void) { return fake_ms; }
static double epoch_ms(void) { return 1764979200000.0; /* 2025-12-06 00:00 UTC */ }
static int plat_utc_offset(void) { return 60; }
/* SIM_SAVES=<prefix> keeps the saves in files, to try a restart */
static FILE *save_file(const char *key, const char *mode)
{
    char path[256];
    const char *prefix = getenv("SIM_SAVES");
    if (!prefix) return NULL;
    snprintf(path, sizeof path, "%s%s", prefix, key);
    return fopen(path, mode);
}
static size_t plat_load(const char *key, void *buf, size_t len)
{
    FILE *f = save_file(key, "rb");
    size_t n = f ? fread(buf, 1, len, f) : 0;
    if (f) fclose(f);
    return n;
}
static void plat_save(const char *key, const void *buf, size_t len)
{
    FILE *f = save_file(key, "wb");
    if (!f) return;
    fwrite(buf, 1, len, f);
    fclose(f);
}
static void plat_beep(pet_beep_t k) { (void)k; }
/* CACCAGOTCHI_LANG=en renders the English screens */
static int plat_load_lang(void)
{
    const char *l = getenv("CACCAGOTCHI_LANG");
    return l && strcmp(l, "en") == 0 ? PET_LANG_EN : -1;
}
static void plat_save_lang(int lang) { (void)lang; }

#endif

/* The wake word setting only matters on the device; the sim keeps it for the session. */
static int sim_wake_mode = -1;
static int plat_load_wake_mode(void) { return sim_wake_mode; }
static void plat_save_wake_mode(int mode) { sim_wake_mode = mode; }
static int sim_doze_min = -1;
static int plat_load_doze_min(void) { return sim_doze_min; }
static void plat_save_doze_min(int minutes) { sim_doze_min = minutes; }
/* Speaker volume: kept for the session; the browser has no speaker level to set. */
static int sim_volume = 70;
static int plat_load_volume(void) { return sim_volume; }
static void plat_save_volume(int volume) { sim_volume = volume; plat_beep(PET_BEEP_CLICK); }
/* The browser has no firmware to update: report "up to date" right away. */
static void plat_check_update(void) { pet_ui_update_status(PET_UPDATE_UP_TO_DATE); }
/* No Wi-Fi in the browser: show what the device does instead. */
static void plat_reset_wifi(void)
{
    pet_ui_notice(PET_TR("(Simulatore) Il dispositivo ora dimentica il Wi-Fi e si riavvia, "
                         "poi mostra l'hotspot di setup. Il pet resta.\n\nUn tasto: indietro.",
                         "(Simulator) The device now forgets the Wi-Fi and restarts, "
                         "then shows the setup hotspot. The pet stays.\n\nAny button: back."));
}
static int sim_offline;
static int plat_offline(void) { return sim_offline; }
static int sim_phones;
static int plat_setup_phones(void) { return sim_phones; }
/* Sample battery numbers, so the battery page can be previewed. */
static int plat_power(pet_power_t *out)
{
    out->percent = 78;
    out->millivolts = 3952;
    out->minutes_left = 125;
    out->busy_pct = 6;
    out->listen_pct = 81;
    out->rest_pct = 13;
    out->est_ma = 76;
    return 1;
}

/* Top bar battery icon: the same sample level as the battery page, or the one
 * set with sim_set_battery. */
static int sim_batt_pct = 78;
static int plat_battery(int *percent)
{
    *percent = sim_batt_pct;
#ifndef __EMSCRIPTEN__
    /* native screenshots: SIM_BATT=d<pct> (on battery), c<pct> (charging), f (full) */
    const char *e = getenv("SIM_BATT");
    if (e && *e) {
        *percent = e[1] ? atoi(e + 1) : 100;
        return e[0] == 'c' ? PET_BATT_CHARGING : e[0] == 'f' ? PET_BATT_FULL : PET_BATT_DISCHARGING;
    }
#endif
    return PET_BATT_DISCHARGING;
}

/* ---- exported to JavaScript ---- */

EMSCRIPTEN_KEEPALIVE uint8_t *sim_framebuffer(void) { return mono; }

EMSCRIPTEN_KEEPALIVE int sim_take_dirty(void)
{
    int d = frame_dirty;
    frame_dirty = 0;
    return d;
}

EMSCRIPTEN_KEEPALIVE void sim_button(int pwr, int long_press)
{
    pet_ui_button(pwr ? PET_BTN_PWR : PET_BTN_BOOT, long_press ? PET_PRESS_LONG : PET_PRESS_CLICK);
}

EMSCRIPTEN_KEEPALIVE void sim_set_speed(double s)
{
    clock_advance();
    speed = s;
}

EMSCRIPTEN_KEEPALIVE double sim_get_speed(void) { return speed; }

EMSCRIPTEN_KEEPALIVE void sim_skip(int seconds)
{
    clock_advance();
    v_epoch_ms += seconds * 1000.0;
}

/* virtual time as unix seconds, for the dev panel clock */
EMSCRIPTEN_KEEPALIVE double sim_time(void) { return (double)plat_now(); }

EMSCRIPTEN_KEEPALIVE void sim_new_egg(void)
{
    clock_advance();
    pet_ui_new_egg();
}

EMSCRIPTEN_KEEPALIVE void sim_reset_clock(void)
{
    last_real_ms = real_ms();
    v_epoch_ms = epoch_ms();
    speed = 1.0;
    pet_ui_save();
}

/* Run an action the way an MCP tool would. Returns the status. */
EMSCRIPTEN_KEEPALIVE int sim_do(int action, int arg, int arg2)
{
    pet_result_t r = pet_ui_do((pet_action_t)action, arg, arg2);
    return (int)r.status;
}

EMSCRIPTEN_KEEPALIVE const char *sim_status_json(void)
{
    static char buf[512];
    pet_status_json(pet_ui_pet(), plat_now(), buf, sizeof buf);
    return buf;
}

/* The voice, as the device would report it: an emotion name of the AI server
 * ("" = neutral) and whether it is speaking. */
EMSCRIPTEN_KEEPALIVE void sim_voice(const char *emotion, int speaking)
{
    pet_ui_set_emotion(emotion);
    pet_ui_set_speaking(speaking);
}

/* What the device does with Wi-Fi and the voice: a conversation is on, the
 * device dozes, the Wi-Fi is lost, and the setup screen. */
EMSCRIPTEN_KEEPALIVE void sim_talking(int on) { pet_ui_set_talking(on); pet_ui_set_status(on ? PET_TR("In ascolto...", "Listening...") : NULL); }
EMSCRIPTEN_KEEPALIVE void sim_doze(int on) { pet_ui_set_dozing(on); }
EMSCRIPTEN_KEEPALIVE void sim_set_offline(int on) { sim_offline = on; }
EMSCRIPTEN_KEEPALIVE void sim_phone(int on) { sim_phones = on; }
EMSCRIPTEN_KEEPALIVE void sim_wifi_setup(int on)
{
    if (on) pet_ui_wifi_setup("Xiaozhi-A1B2", "http://192.168.4.1");
    else pet_ui_notice(NULL);
}

EMSCRIPTEN_KEEPALIVE void sim_set_battery(int percent) { sim_batt_pct = percent; }
EMSCRIPTEN_KEEPALIVE void sim_power_off(int battery) { pet_ui_power_off(battery); }
EMSCRIPTEN_KEEPALIVE void sim_gift_card(const char *message, const char *from) { pet_ui_gift_set(message, from); }
EMSCRIPTEN_KEEPALIVE const char *sim_diary_json(int days)
{
    static char buf[1536];
    pet_diary_json(plat_now(), plat_utc_offset(), days, buf, sizeof buf);
    return buf;
}

/* Cheat for testing: set a stat (0 fullness, 1 hydration, 2 fiber, 3 junk,
 * 4 happiness, 5 health, 6 bowel, 7 floor poops, 8 sick). */
EMSCRIPTEN_KEEPALIVE void sim_set_stat(int which, double v)
{
    pet_t *p = pet_ui_pet();
    float f = (float)v;
    switch (which) {
    case 0: p->fullness = f; break;
    case 1: p->hydration = f; break;
    case 2: p->fiber = f; break;
    case 3: p->junk = f; break;
    case 4: p->happiness = f; break;
    case 5: p->health = f; break;
    case 6: p->bowel = f; break;
    case 7: p->floor_poops = (uint8_t)v; break;
    case 8: p->sick = (uint8_t)v; break;
    default: break;
    }
}

static void loop(void)
{
    lv_timer_handler();
    pet_ui_tick((uint32_t)real_ms());
}

static void setup(void)
{
    lv_init();
    lv_tick_set_cb(tick_cb);
    lv_display_t *disp = lv_display_create(W, H);
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_RGB565);
    lv_display_set_flush_cb(disp, flush_cb);
    lv_display_set_buffers(disp, draw_buf, NULL, sizeof(draw_buf), LV_DISPLAY_RENDER_MODE_FULL);

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_white(), 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    last_real_ms = real_ms();
    v_epoch_ms = epoch_ms();
#ifdef __EMSCRIPTEN__
    v_epoch_ms += js_time_offset();
#endif
    srand((unsigned)epoch_ms());

    static const pet_platform_t pf = {
        .now = plat_now,
        .utc_offset_min = plat_utc_offset,
        .load = plat_load,
        .save = plat_save,
        .beep = plat_beep,
        .random = plat_random,
        .idle_frame_ms = 1000,
        .load_lang = plat_load_lang,
        .save_lang = plat_save_lang,
        .load_wake_mode = plat_load_wake_mode,
        .save_wake_mode = plat_save_wake_mode,
        .load_doze_min = plat_load_doze_min,
        .save_doze_min = plat_save_doze_min,
        .load_volume = plat_load_volume,
        .save_volume = plat_save_volume,
        .power = plat_power,
        .reset_wifi = plat_reset_wifi,
        .check_update = plat_check_update,
        .version = SIM_VERSION,
        .battery = plat_battery,
        .offline = plat_offline,
        .setup_phones = plat_setup_phones,
    };
    pet_ui_create(scr, &pf);
}

#ifdef __EMSCRIPTEN__

int main(void)
{
    setup();
    emscripten_set_main_loop(loop, 0, 0);
    return 0;
}

#else

int main(int argc, char **argv)
{
    bool speaking = false, talking = false;
    setup();
    if (getenv("SIM_CARD")) pet_ui_gift_set(getenv("SIM_CARD"), getenv("SIM_FROM"));
    if (getenv("SIM_JOY")) pet_ui_pet()->happiness = (float)atoi(getenv("SIM_JOY"));
    const char *script = argc > 2 ? argv[2] : "";
    for (const char *c = script; *c; c++) {
        switch (*c) {
        case 'b': sim_button(0, 0); break;
        case 'p': sim_button(1, 0); break;
        case 'B': sim_button(0, 1); break;
        case 'P': sim_button(1, 1); break;
        case 'h': sim_skip(3600); break;
        case 'w': break;
        case 'd': pet_ui_do(PET_ACT_LOG_POOP, 1 + rand() % 7, rand() % 6); break;
        case 's': pet_ui_set_speaking(speaking = !speaking); break;
        case 't': pet_ui_say("Bla bla bla!", 6000); break;
        case 'c': pet_ui_gift_set("Un altro biglietto", "Voce"); break;
        case 'W': pet_ui_welcome(); break;
        case 'n': pet_ui_notice("Wi-Fi setup"); break;
        case 'N': pet_ui_notice(NULL); break;
        case 'q': sim_wifi_setup(1); break;
        case 'j': sim_phone(!sim_phones); break;
        case 'z': sim_doze(!pet_ui_dozing()); break;
        case 'k': sim_talking(talking = !talking); break;
        case 'f': sim_set_offline(!sim_offline); break;
        case 'o': pet_ui_power_off(false); break;
        case 'O': pet_ui_power_off(true); break;
        case '{': {
            char name[16] = "";
            size_t n = strcspn(++c, "}");
            if (n < sizeof name) memcpy(name, c, n);
            c += n;
            if (!*c) c--;
            pet_ui_set_emotion(name);
            break;
        }
        default: continue;
        }
        /* let a simulated second pass so animations advance */
        for (int i = 0; i < 20; i++) {
            fake_ms += 50;
            loop();
        }
    }
    loop();
    lv_refr_now(NULL);
    const char *out = argc > 1 ? argv[1] : "screen.pbm";
    FILE *f = fopen(out, "wb");
    if (!f) return 1;
    fprintf(f, "P4\n%d %d\n", W, H);
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x += 8) {
            uint8_t b = 0;
            for (int i = 0; i < 8; i++) b |= (uint8_t)(mono[y * W + x + i] << (7 - i));
            fputc(b, f);
        }
    fclose(f);
    printf("%s\n", sim_status_json());
    return 0;
}

#endif
