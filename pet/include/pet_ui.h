/*
 * CaccaGotchi screens for a 200x200 black-and-white display, built on LVGL 9
 * and the pet core. No ESP-IDF code: the firmware and the WebAssembly
 * simulator each supply a pet_platform_t and feed in button presses.
 *
 * Buttons (the board only has two):
 *   BOOT click  next item          PWR click  choose / OK
 *   BOOT long   on the home screen: talk (platform->talk); elsewhere: back
 *   (PWR long stays the firmware's power-off)
 * In the left-or-right game, BOOT = left and PWR = right.
 *
 * Call everything from the thread that owns LVGL (hold the LVGL lock on the
 * device).
 */
#ifndef CACCAGOTCHI_PET_UI_H
#define CACCAGOTCHI_PET_UI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lvgl.h"
#include "pet.h"

#ifdef __cplusplus
extern "C" {
#endif

/* unscii 8/16 plus the accented letters and quotes Italian text needs (pet_font.c) */
LV_FONT_DECLARE(pet_font_8)
LV_FONT_DECLARE(pet_font_16)

typedef enum { PET_BTN_BOOT, PET_BTN_PWR } pet_button_t;
typedef enum { PET_PRESS_CLICK, PET_PRESS_LONG } pet_press_t;
/* Wake word ("listening") setting, on the Stats screen's listening page.
 * Saved as its number: only append. The firmware decides what "night" means.
 * AUTO (the default): on, but after the doze time with no button press or
 * conversation the device dozes (wake word and Wi-Fi off); a button wakes it.
 * AUTO_NIGHT_OFF: the same, and the wake word stays off at night.
 * ON: always listening, never dozes. OFF: never listening.
 * NIGHT_OFF (never dozing) is no longer offered: a saved one loads as
 * AUTO_NIGHT_OFF (pet_wake_mode_normalize). */
typedef enum {
    PET_WAKE_ON, PET_WAKE_NIGHT_OFF, PET_WAKE_OFF, PET_WAKE_AUTO, PET_WAKE_AUTO_NIGHT_OFF, PET_WAKE_COUNT
} pet_wake_mode_t;
/* A saved value as one of the offered modes (AUTO if unknown or none). */
int pet_wake_mode_normalize(int mode);
/* Doze time choices for the auto modes, in minutes. */
#define PET_DOZE_CHOICES {3, 5, 10, 15}
#define PET_DOZE_DEFAULT_MIN 5
/* Speaker volume choices (0-100) on the Stats screen; PWR goes to the next one. */
#define PET_VOLUME_CHOICES {30, 50, 70, 85, 100}
/* Battery and power, from the device (Stats screen, second page). */
typedef struct {
    int percent;                         /* 0-100, -1 if unknown */
    int millivolts;
    int minutes_left;                    /* -1 still estimating, -2 charging or on USB */
    int busy_pct, listen_pct, rest_pct;  /* share of time since power-on */
    int est_ma;                          /* estimated average draw, -1 if unknown */
} pet_power_t;
/* Battery icon in the top bar (pet_platform_t.battery). */
typedef enum {
    PET_BATT_NONE = -1,     /* no reading / no cell: no icon */
    PET_BATT_DISCHARGING,   /* on battery */
    PET_BATT_CHARGING,      /* on USB power, charging: the top bar shows the progress */
    PET_BATT_FULL           /* on USB power, charged */
} pet_batt_state_t;
typedef enum { PET_BEEP_ATTENTION, PET_BEEP_HAPPY, PET_BEEP_SAD, PET_BEEP_CLICK, PET_BEEP_LOW_BATTERY } pet_beep_t;
/* Voice server (Settings page), pet_platform_t.load_server / save_server. */
typedef enum {
    PET_SERVER_XIAOZHI,       /* xiaozhi.me (the cloud) */
    PET_SERVER_LOCAL,         /* the local server on a Mac (tools/voicelab) */
    PET_SERVER_LOCAL_MISSING, /* local chosen, not found at power on: XiaoZhi is used */
} pet_server_t;
/* The local server's voices (Settings page, under Server, and by asking the pet). Same
 * order as VOICES in tools/voicelab/server.py. */
#define PET_VOICE_COUNT 5
#define PET_VOICE_NAMES {"Marco", "Bruno", "Cucciolo", "Giulia", "User"}

typedef struct {
    int64_t (*now)(void);           /* unix seconds (wall clock, from RTC/SNTP) */
    int (*utc_offset_min)(void);    /* local time = now + offset */
    /* Small saves by name ("pet2", "diary", "gift"; "pet" is only read: it is what
     * releases up to 0.8 wrote, left alone so that going back to one still
     * finds its pet). load returns the bytes read, 0 if none. */
    size_t (*load)(const char *key, void *buf, size_t len);
    void (*save)(const char *key, const void *buf, size_t len);
    void (*beep)(pet_beep_t kind);  /* optional */
    uint32_t (*random)(void);
    uint32_t idle_frame_ms;         /* idle animation period, 0 = 1000 */
    void (*talk)(void);             /* optional: start/stop a voice conversation */
    int (*load_lang)(void);         /* optional: saved pet_lang_t, -1 if none */
    void (*save_lang)(int lang);    /* optional: kept apart from the pet, so a new egg keeps it */
    int (*load_wake_mode)(void);    /* optional: saved pet_wake_mode_t, -1 if none; NULL hides the setting */
    void (*save_wake_mode)(int mode);
    int (*load_doze_min)(void);     /* optional: saved doze time in minutes, -1 if none; NULL hides the setting */
    void (*save_doze_min)(int minutes);
    int (*load_volume)(void);       /* optional: speaker volume 0-100, read each time the Stats screen opens; NULL hides the setting */
    void (*save_volume)(int volume); /* sets and keeps it (the device also plays a short sound at the new volume) */
    int (*max_volume)(void);        /* optional: loudest choice offered now (the device may cap it); NULL = 100 */
    int (*power)(pet_power_t *out); /* optional: nonzero if filled; NULL hides the battery page */
    /* optional: the owner did an action from the menu (not pet_ui_do), called
     * once its animation is over. r->msg is what the pet said. */
    void (*acted)(pet_action_t action, int arg, int arg2, const pet_result_t *r);
    /* optional: forget the saved Wi-Fi and go back to the setup hotspot (the
     * device restarts). The pet is saved first and kept. NULL hides the option. */
    void (*reset_wifi)(void);
    /* optional: check for a firmware update now (it is also checked daily and
     * at power on); report how it went with pet_ui_update_status. NULL hides
     * the option. */
    void (*check_update)(void);
    /* optional: the running firmware version, shown on the settings page
     * under the update check. NULL or "" shows nothing. */
    const char *version;
    /* optional: battery for the top bar, read at each home screen frame (keep
     * it cheap, and steady: a changing value redraws the e-paper). Returns a
     * pet_batt_state_t and sets *percent (0-100). NULL: no icon. */
    int (*battery)(int *percent);
    /* optional: the owner wrapped the device as a gift; the parcel is on the
     * screen. The device forgets the Wi-Fi and switches itself off. */
    void (*gift_wrapped)(void);
    /* optional: nonzero while the device should be online but has had no Wi-Fi
     * for a while (not while dozing): the top bar says so. Read at each home
     * screen frame, so keep it cheap. */
    int (*offline)(void);
    /* optional: how many phones are on the setup hotspot, negative when it is
     * off. Read at each tick while the Wi-Fi setup screen is up: keep it cheap. */
    int (*setup_phones)(void);
    /* optional: the voice server (pet_server_t), and switching it: the device
     * saves the choice and restarts (the pet is saved first). NULL hides it. */
    int (*load_server)(void);
    void (*save_server)(int server); /* PET_SERVER_XIAOZHI or PET_SERVER_LOCAL */
    /* optional: the local server's voice (0..PET_VOICE_COUNT-1), shown only while the local
     * server is in use; saving applies from the pet's next sentence. NULL hides it. */
    int (*load_voice)(void);
    void (*save_voice)(int voice);
} pet_platform_t;

/* "Updates" row on the settings page, set by the platform after check_update. */
typedef enum { PET_UPDATE_IDLE, PET_UPDATE_CHECKING, PET_UPDATE_UP_TO_DATE, PET_UPDATE_FAILED } pet_update_status_t;

/* Build the UI on `parent` (a 200x200 screen) and load or create the pet. */
void pet_ui_create(lv_obj_t *parent, const pet_platform_t *platform);
/* Call often (every 50-200 ms) with a monotonic millisecond clock. */
void pet_ui_tick(uint32_t ms);
/* True while the idle animation is in its slow, quiet pace (nothing on
 * screen but the pet, no recent button): the platform may then call
 * pet_ui_tick less often (once a second is enough) to save battery. */
bool pet_ui_quiet(void);
/* Battery: the device dozes (Wi-Fi and wake word off). The idle animation
 * stops, "Zzz" replaces the clock, and the home screen is redrawn only when
 * something it shows changes (mood, poops, "!", night, age...). */
void pet_ui_set_dozing(bool dozing);
bool pet_ui_dozing(void);
/* What kind of screen is up: 0 home (with its action animations), 1 the game,
 * 2 a menu, page or notice. A change is a good time for a full e-paper refresh. */
int pet_ui_screen_kind(void);
void pet_ui_button(pet_button_t btn, pet_press_t press);

/* Run an action as if chosen from the menu, with its animation. For MCP
 * tools and voice commands. PET_ACT_PLAY skips the game: arg = rounds won.
 * arg2 is the optional second argument (log_poop: weight in 100 g). */
pet_result_t pet_ui_do(pet_action_t action, int arg, int arg2);
/* Show a speech bubble, e.g. the assistant's reply. An open menu or game stays
 * open: the bubble is seen only if the menu is closed in time. */
void pet_ui_say(const char *text, uint32_t ms);
/* Full-screen system message (Wi-Fi setup, activation code, power off).
 * NULL or "" removes it. Any button also dismisses it. */
void pet_ui_notice(const char *text);
/* The Wi-Fi setup screen, a notice with a QR code to join the setup hotspot (an
 * open network). Once a phone is on it (setup_phones), the screen says how to
 * open the setup page there: after a join from a code, neither iPhone nor
 * Android opens it by itself. pet_ui_notice(NULL) removes it. */
void pet_ui_wifi_setup(const char *ssid, const char *url);
/* Short status shown in the top bar instead of the pet's name, e.g.
 * "Listening...". NULL or "" shows the name again. */
void pet_ui_set_status(const char *text);
/* How the update check started with check_update went (pet_update_status_t).
 * When a new version is found the platform installs it and restarts instead. */
void pet_ui_update_status(int status);
void pet_ui_new_egg(void);
/* The AI's emotion for what it is saying ("happy", "sad", "surprised"...), shown
 * on the pet's face on the home screen. "neutral", unknown or NULL: its own mood. */
void pet_ui_set_emotion(const char *emotion);
/* A conversation is on: the home screen says how to end it. */
void pet_ui_set_talking(bool talking);
/* While the voice is speaking, the mouth moves. */
void pet_ui_set_speaking(bool speaking);
/* Holiday mode, as from the options page. */
void pet_ui_set_holiday(bool on);
/* The clock was just set or corrected: a big step is not time the pet lived. */
void pet_ui_clock_jumped(void);
/* About to lose power: saves the pet and leaves a picture on the e-paper that
 * says so (battery: because it is empty). Nothing changes on screen after. */
void pet_ui_power_off(bool battery);
/* Gift mode. set: the card's text, used when the owner wraps the device from the
 * options page. active: wrapped and not opened yet: the parcel covers
 * everything, notices wait behind it and nothing speaks. */
void pet_ui_gift_set(const char *message, const char *from);
bool pet_ui_gift_active(void);
/* After a gift was opened (kept over a restart): due until the device is online
 * and calls pet_ui_welcome, which shows the new owner how to talk to the pet. */
bool pet_ui_welcome_due(void);
void pet_ui_welcome(void);
pet_t *pet_ui_pet(void);
void pet_ui_save(void);

#ifdef __cplusplus
}
#endif
#endif
