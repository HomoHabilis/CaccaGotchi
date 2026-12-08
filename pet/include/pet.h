/*
 * CaccaGotchi pet core: state, mechanics and actions.
 *
 * Plain C99, no LVGL, no ESP-IDF, no heap. The same file builds into the
 * ESP32 firmware and into the WebAssembly simulator. All time is unix
 * seconds supplied by the caller, so the simulator can fast-forward and the
 * firmware can catch up after deep sleep.
 *
 * Actions are described by a table (pet_action_info) with a name, a
 * description and an optional integer argument, so each one can be exposed
 * one-to-one as a XiaoZhi device-side MCP tool (e.g. "self.pet.log_poop").
 */
#ifndef CACCAGOTCHI_PET_H
#define CACCAGOTCHI_PET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PET_SAVE_MAGIC   0x43414343u /* "CACC" */
#define PET_SAVE_VERSION 1
#define PET_NAME_LEN     12
#define PET_LOG_LEN      16
#define PET_MAX_FLOOR    4
#define PET_EVENT_QUEUE  8
#define PET_POOP_MAX_HG  10 /* 1 kg */
/* Screen language. Italian is the default; English can be chosen on the Stato
 * screen. Voice prompts and MCP tool descriptions are not affected. */
typedef enum { PET_LANG_IT, PET_LANG_EN, PET_LANG_COUNT } pet_lang_t;
extern pet_lang_t pet_lang;
#define PET_TR(it, en) (pet_lang == PET_LANG_EN ? (en) : (it))

/* Times before 2020 mean "clock not set yet": the pet waits. */
#define PET_MIN_VALID_TIME 1577836800

typedef enum {
    PET_STAGE_EGG,
    PET_STAGE_BABY,
    PET_STAGE_KID,
    PET_STAGE_ADULT,
    PET_STAGE_GONE, /* ran away down the drain */
} pet_stage_t;

typedef enum {
    PET_FOOD_MEAL,
    PET_FOOD_VEGGIES,
    PET_FOOD_SNACK,
    PET_FOOD_COUNT,
} pet_food_t;

/* What the face should show, most important first. */
typedef enum {
    PET_MOOD_HAPPY,
    PET_MOOD_OK,
    PET_MOOD_SAD,
    PET_MOOD_HUNGRY,
    PET_MOOD_THIRSTY,
    PET_MOOD_URGENT, /* needs the potty */
    PET_MOOD_SICK,
    PET_MOOD_SLEEPING,
} pet_mood_t;

typedef enum {
    PET_POOP_TOILET,
    PET_POOP_FLOOR,
    PET_POOP_OWNER, /* logged by the human, not the pet */
} pet_poop_where_t;

typedef struct {
    int64_t time;
    uint8_t bristol;   /* 1..7 */
    uint8_t where;     /* pet_poop_where_t */
    uint8_t weight_hg; /* weight in 100 g steps, 0 = not given (fits in old padding) */
} pet_poop_t;

typedef enum {
    PET_EV_NONE,
    PET_EV_HATCHED,
    PET_EV_GREW,
    PET_EV_NEEDS_POTTY,
    PET_EV_ACCIDENT,
    PET_EV_SICK,
    PET_EV_HUNGRY,
    PET_EV_THIRSTY,
    PET_EV_FELL_ASLEEP,
    PET_EV_WOKE_UP,
    PET_EV_GONE,
} pet_event_t;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    char name[PET_NAME_LEN];

    int64_t born;        /* egg laid */
    int64_t hatched;     /* 0 while an egg */
    int64_t last_update;
    int16_t utc_offset_min; /* for the sleep schedule */

    uint8_t stage;     /* pet_stage_t */
    uint8_t asleep;
    uint8_t sick;
    uint8_t floor_poops;
    uint8_t warned;    /* PET_EV_* already announced, bit per event */

    /* 0..100 */
    float fullness;
    float hydration;
    float fiber;
    float junk;
    float happiness;
    float health;
    float gut;   /* food still digesting */
    float bowel; /* ready to come out; 60 = urgent, 100 = accident */

    uint16_t golden_poops; /* perfect Bristol 4 in the toilet */
    uint16_t toilet_poops;
    uint16_t accidents;
    uint16_t owner_logs;

    pet_poop_t log[PET_LOG_LEN]; /* ring buffer, newest at log_head-1 */
    uint8_t log_head;
    uint8_t log_count;

    uint32_t rng;

    /* not meaningful across saves, but harmless */
    uint8_t ev_head, ev_count;
    uint8_t events[PET_EVENT_QUEUE];
} pet_t;

/* ---- lifecycle ---- */
void pet_init(pet_t *p, const char *name, int64_t now, uint32_t seed);
/* Advance the simulation to `now`. Long gaps are processed in steps. */
void pet_update(pet_t *p, int64_t now);
/* Pop the next event for the UI, PET_EV_NONE when empty. */
pet_event_t pet_next_event(pet_t *p);
bool pet_load(pet_t *p, const void *data, size_t len);

pet_mood_t pet_mood(const pet_t *p);
uint32_t pet_age_days(const pet_t *p, int64_t now);
const char *pet_stage_name(pet_stage_t s);   /* English, for the JSON status */
const char *pet_stage_label(pet_stage_t s);  /* shown on screen, in pet_lang */
const char *pet_food_name(pet_food_t f);
/* A one-line description of a Bristol type, for the poop log. */
const char *pet_bristol_name(int type);
/* The most recent poop entry, i = 0 newest. NULL past the end. */
const pet_poop_t *pet_log_get(const pet_t *p, int i);

/* ---- actions ---- */
typedef enum {
    PET_ACT_FEED,     /* arg: pet_food_t */
    PET_ACT_DRINK,
    PET_ACT_POTTY,
    PET_ACT_FLUSH,
    PET_ACT_PLAY,     /* arg: games won out of 5 (the UI runs the game) */
    PET_ACT_MEDICINE,
    PET_ACT_LOG_POOP, /* arg: the owner's own Bristol type 1..7, arg2: weight in 100 g (0 = not given);
                         the CaccaGotchi eats it */
    PET_ACT_COUNT,
} pet_action_t;

typedef enum {
    PET_OK,
    PET_REFUSED,  /* valid, but the pet said no (too full, not sick...) */
    PET_INVALID,  /* bad argument, or the pet is an egg / gone */
} pet_status_t;

typedef struct {
    pet_status_t status;
    int bristol;     /* PET_ACT_POTTY: 1..7, 0 if nothing came out */
    bool golden;
    const char *msg; /* short, fits 2 lines of 24 chars */
} pet_result_t;

typedef struct {
    const char *name;        /* MCP tool suffix, e.g. "log_poop" */
    const char *label;       /* menu label */
    const char *description; /* for the MCP tool / voice assistant */
    const char *arg_name;    /* NULL if no argument */
    int arg_min, arg_max;
    const char *arg2_name;   /* optional second argument, NULL if none */
    int arg2_min, arg2_max;
} pet_action_info_t;

const pet_action_info_t *pet_action_info(pet_action_t a);
pet_result_t pet_do2(pet_t *p, pet_action_t a, int arg, int arg2, int64_t now);
/* pet_do2 with arg2 = 0 */
pet_result_t pet_do(pet_t *p, pet_action_t a, int arg, int64_t now);

/* At night the pet sleeps and refuses actions: the first try gets "let me
 * sleep", the 2nd or 3rd within 5 minutes wakes it (a little health and
 * happiness lost; that try does nothing else). It stays up while it is
 * looked after and falls back asleep 10 minutes after the last action.
 * Cleaning the floor and logging the owner's poop work while it sleeps. This state is in RAM only.
 * True while it is up at night because someone woke it. */
bool pet_woken_at_night(const pet_t *p, int64_t now);

/* Compact JSON status for an MCP "get_status" tool. Returns bytes written. */
int pet_status_json(const pet_t *p, int64_t now, char *buf, size_t len);

#ifdef __cplusplus
}
#endif
#endif
