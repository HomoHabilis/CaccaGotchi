/* CaccaGotchi pet core. See pet.h. */
#include "pet.h"

#include <stdio.h>
#include <string.h>

/* ---- tuning (per hour unless noted) ---- */
#define HATCH_SECS        120     /* egg -> baby */
#define KID_DAYS          1
#define ADULT_DAYS        3
#define STEP_SECS         60      /* simulation granularity */
#define MAX_CATCHUP_SECS  (14 * 86400)

#define FULLNESS_DECAY    6.0f
#define FULLNESS_DECAY_BABY 8.0f
#define HYDRATION_DECAY   8.0f
#define FIBER_DECAY       5.0f
#define JUNK_DECAY        6.0f
#define HAPPY_DECAY       3.0f
#define HAPPY_DECAY_POOP  3.0f    /* per floor poop */
#define DIGEST_RATE       14.0f   /* gut -> bowel */
#define SLEEP_FACTOR      0.35f
#define HEAL_RATE         3.0f

#define BOWEL_URGENT      60.0f
#define BOWEL_ACCIDENT    100.0f
#define BOWEL_MIN_POTTY   25.0f
#define SICK_BELOW        35.0f

/* Woken at night: the first try is refused, the 2nd or 3rd within
 * NIGHT_TRY_WINDOW wakes it, grumpy and a little worse for it. It stays up
 * while it is being looked after and falls back asleep after NIGHT_AWAKE_SECS
 * without any action. */
#define NIGHT_TRY_WINDOW  (5 * 60)
#define NIGHT_AWAKE_SECS  (10 * 60)
#define NIGHT_WAKE_HEALTH 3.0f
#define NIGHT_WAKE_HAPPY  10.0f

enum { WARN_POTTY = 1, WARN_HUNGRY = 2, WARN_THIRSTY = 4 };

static float clampf(float v) { return v < 0 ? 0 : (v > 100 ? 100 : v); }

static uint32_t rnd(pet_t *p)
{
    /* xorshift32 */
    uint32_t x = p->rng ? p->rng : 0x9E3779B9u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    p->rng = x;
    return x;
}

static void push_event(pet_t *p, pet_event_t e)
{
    if (p->ev_count >= PET_EVENT_QUEUE) return;
    p->events[(p->ev_head + p->ev_count) % PET_EVENT_QUEUE] = (uint8_t)e;
    p->ev_count++;
}

/* Night wake-ups live in RAM only: pet_t is the saved blob and must keep its
 * layout, so old saves still load. After a reboot the pet simply goes back
 * to sleep. One pet per program (firmware, simulator). */
static struct {
    int64_t awake_until;  /* woken at night: stays up until then */
    int64_t first_try;    /* first refused try of the current series */
    uint8_t tries;
    uint8_t needed;       /* 2 or 3, drawn at the first try */
} night;

static void night_reset(void)
{
    memset(&night, 0, sizeof night);
}

bool pet_woken_at_night(const pet_t *p, int64_t now)
{
    return !p->asleep && now < night.awake_until;
}

pet_event_t pet_next_event(pet_t *p)
{
    if (!p->ev_count) return PET_EV_NONE;
    pet_event_t e = (pet_event_t)p->events[p->ev_head];
    p->ev_head = (p->ev_head + 1) % PET_EVENT_QUEUE;
    p->ev_count--;
    return e;
}

static void log_poop(pet_t *p, int64_t t, int bristol, pet_poop_where_t where, int weight_hg)
{
    pet_poop_t *e = &p->log[p->log_head];
    e->time = t;
    e->bristol = (uint8_t)bristol;
    e->where = (uint8_t)where;
    e->weight_hg = (uint8_t)weight_hg;
    p->log_head = (p->log_head + 1) % PET_LOG_LEN;
    if (p->log_count < PET_LOG_LEN) p->log_count++;
}

const pet_poop_t *pet_log_get(const pet_t *p, int i)
{
    if (i < 0 || i >= p->log_count) return NULL;
    return &p->log[(p->log_head + PET_LOG_LEN - 1 - i) % PET_LOG_LEN];
}

void pet_init(pet_t *p, const char *name, int64_t now, uint32_t seed)
{
    memset(p, 0, sizeof(*p));
    night_reset();
    p->magic = PET_SAVE_MAGIC;
    p->version = PET_SAVE_VERSION;
    p->size = (uint16_t)sizeof(pet_t);
    strncpy(p->name, name ? name : "Cacca", PET_NAME_LEN - 1);
    p->born = now;
    p->last_update = now;
    p->stage = PET_STAGE_EGG;
    p->fullness = 60;
    p->hydration = 60;
    p->fiber = 50;
    p->happiness = 70;
    p->health = 100;
    p->rng = seed ? seed : 0x1234567u;
}

bool pet_load(pet_t *p, const void *data, size_t len)
{
    if (len != sizeof(pet_t)) return false;
    const pet_t *s = (const pet_t *)data;
    if (s->magic != PET_SAVE_MAGIC || s->version != PET_SAVE_VERSION || s->size != sizeof(pet_t))
        return false;
    memcpy(p, data, len);
    p->ev_head = p->ev_count = 0;
    night_reset();
    return true;
}

static int local_hour(const pet_t *p, int64_t t)
{
    int64_t s = t + (int64_t)p->utc_offset_min * 60;
    s %= 86400;
    if (s < 0) s += 86400;
    return (int)(s / 3600);
}

static bool bedtime(const pet_t *p, int64_t t)
{
    int h = local_hour(p, t);
    int sleep_at = p->stage == PET_STAGE_BABY ? 20 : 22;
    int wake_at = p->stage == PET_STAGE_BABY ? 8 : 7;
    return h >= sleep_at || h < wake_at;
}

static int bristol_for(pet_t *p)
{
    if (p->sick) return 6 + (int)(rnd(p) % 2);
    int b = 4;
    if (p->hydration < 25) b -= 2;
    else if (p->hydration < 45) b -= 1;
    if (p->fiber < 20) b -= 1;
    else if (p->fiber > 90) b += 1;
    if (p->junk > 60) b += 2;
    else if (p->junk > 35) b += 1;
    /* a little luck either way, but never off a perfect diet */
    if (b != 4) {
        uint32_t r = rnd(p) % 5;
        if (r == 0) b--;
        else if (r == 1) b++;
    }
    return b < 1 ? 1 : (b > 7 ? 7 : b);
}

static void warn_once(pet_t *p, bool cond, uint8_t bit, pet_event_t e)
{
    if (cond && !(p->warned & bit)) {
        p->warned |= bit;
        push_event(p, e);
    } else if (!cond) {
        p->warned &= (uint8_t)~bit;
    }
}

static void step(pet_t *p, int64_t t, float dt_s)
{
    if (p->stage == PET_STAGE_GONE) return;
    if (p->stage == PET_STAGE_EGG) {
        if (t - p->born >= HATCH_SECS) {
            p->stage = PET_STAGE_BABY;
            p->hatched = t;
            push_event(p, PET_EV_HATCHED);
        }
        return;
    }

    float h = dt_s / 3600.0f;

    bool sleep = bedtime(p, t) && t >= night.awake_until;
    if (!bedtime(p, t)) night.awake_until = 0; /* morning: forget the night */
    if (sleep != (bool)p->asleep) {
        p->asleep = sleep;
        push_event(p, sleep ? PET_EV_FELL_ASLEEP : PET_EV_WOKE_UP);
    }
    float m = p->asleep ? SLEEP_FACTOR : 1.0f;

    p->fullness -= (p->stage == PET_STAGE_BABY ? FULLNESS_DECAY_BABY : FULLNESS_DECAY) * h * m;
    p->hydration -= HYDRATION_DECAY * h * m;
    p->fiber -= FIBER_DECAY * h;
    p->junk -= JUNK_DECAY * h;
    p->happiness -= (HAPPY_DECAY * m + HAPPY_DECAY_POOP * p->floor_poops) * h;

    float d = DIGEST_RATE * h;
    if (d > p->gut) d = p->gut;
    p->gut -= d;
    p->bowel += d;

    if (p->bowel >= BOWEL_ACCIDENT) {
        int b = bristol_for(p);
        if (p->floor_poops < PET_MAX_FLOOR) p->floor_poops++;
        p->accidents++;
        p->bowel = 0;
        p->happiness -= 10;
        log_poop(p, t, b, PET_POOP_FLOOR, 0);
        push_event(p, PET_EV_ACCIDENT);
    }
    warn_once(p, p->bowel >= BOWEL_URGENT, WARN_POTTY, PET_EV_NEEDS_POTTY);
    warn_once(p, p->fullness < 20, WARN_HUNGRY, PET_EV_HUNGRY);
    warn_once(p, p->hydration < 20, WARN_THIRSTY, PET_EV_THIRSTY);

    /* health lost per hour; full neglect takes about a day to get sick and
     * another to go down the drain, so a day at work is survivable */
    float bad = 0;
    if (p->fullness < 10) bad += 1.5f;
    if (p->hydration < 10) bad += 2.0f;
    bad += 0.75f * p->floor_poops;
    if (p->junk > 70) bad += 0.5f;
    if (p->sick) bad += 1.0f;
    if (p->bowel >= BOWEL_URGENT && p->hydration < 25) bad += 0.5f; /* constipated */
    if (bad == 0) p->health += HEAL_RATE * h;
    else p->health -= bad * h * (p->asleep ? 0.5f : 1.0f);

    p->fullness = clampf(p->fullness);
    p->hydration = clampf(p->hydration);
    p->fiber = clampf(p->fiber);
    p->junk = clampf(p->junk);
    p->happiness = clampf(p->happiness);
    p->health = clampf(p->health);

    if (!p->sick && p->health < SICK_BELOW) {
        p->sick = 1;
        push_event(p, PET_EV_SICK);
    }
    if (p->health <= 0) {
        p->stage = PET_STAGE_GONE;
        push_event(p, PET_EV_GONE);
        return;
    }

    uint32_t days = (uint32_t)((t - p->hatched) / 86400);
    pet_stage_t want = days >= ADULT_DAYS ? PET_STAGE_ADULT : (days >= KID_DAYS ? PET_STAGE_KID : PET_STAGE_BABY);
    if (want != p->stage) {
        p->stage = (uint8_t)want;
        push_event(p, PET_EV_GREW);
    }
}

void pet_update(pet_t *p, int64_t now)
{
    /* no clock yet (device before Wi-Fi): stand still */
    if (now < PET_MIN_VALID_TIME) return;
    /* created before the clock was set: start life now */
    if (p->last_update < PET_MIN_VALID_TIME) {
        p->born = p->last_update = now;
        return;
    }
    if (now <= p->last_update) return;
    int64_t t = p->last_update;
    if (now - t > MAX_CATCHUP_SECS) t = now - MAX_CATCHUP_SECS;
    while (t < now) {
        int64_t dt = now - t;
        if (dt > STEP_SECS) dt = STEP_SECS;
        t += dt;
        step(p, t, (float)dt);
    }
    p->last_update = now;
}

pet_mood_t pet_mood(const pet_t *p)
{
    if (p->asleep) return PET_MOOD_SLEEPING;
    if (p->sick) return PET_MOOD_SICK;
    if (p->bowel >= BOWEL_URGENT) return PET_MOOD_URGENT;
    if (p->hydration < 20) return PET_MOOD_THIRSTY;
    if (p->fullness < 20) return PET_MOOD_HUNGRY;
    if (p->happiness < 30 || p->floor_poops) return PET_MOOD_SAD;
    if (p->happiness >= 70 && p->health >= 70) return PET_MOOD_HAPPY;
    return PET_MOOD_OK;
}

uint32_t pet_age_days(const pet_t *p, int64_t now)
{
    if (!p->hatched || now < p->hatched) return 0;
    return (uint32_t)((now - p->hatched) / 86400);
}

const char *pet_stage_name(pet_stage_t s)
{
    static const char *n[] = {"egg", "baby", "kid", "adult", "gone"};
    return s <= PET_STAGE_GONE ? n[s] : "?";
}

pet_lang_t pet_lang = PET_LANG_IT;

/* What the screen shows; pet_stage_name() stays English for the JSON status. */
const char *pet_stage_label(pet_stage_t s)
{
    static const char *n[PET_LANG_COUNT][5] = {
        {"uovo", "bebè", "bimbo", "adulto", "andato"},
        {"egg", "baby", "kid", "adult", "gone"}};
    return s <= PET_STAGE_GONE ? n[pet_lang][s] : "?";
}

const char *pet_food_name(pet_food_t f)
{
    static const char *n[PET_LANG_COUNT][PET_FOOD_COUNT] = {
        {"Pasto", "Verdure", "Snack"}, {"Meal", "Veggies", "Snack"}};
    return f < PET_FOOD_COUNT ? n[pet_lang][f] : "?";
}

const char *pet_bristol_name(int type)
{
    static const char *n[PET_LANG_COUNT][8] = {
        {"?", "Sassolini", "Grumosa", "Screpolata", "Serpentello", "Morbidelli", "Pappetta", "Liquida"},
        {"?", "Rabbit pellets", "Lumpy log", "Cracked log", "Smooth snake", "Soft blobs", "Mushy",
         "Pure liquid"}};
    return n[pet_lang][type >= 1 && type <= 7 ? type : 0];
}

static const pet_action_info_t ACTIONS[PET_ACT_COUNT] = {
    [PET_ACT_FEED] = {"feed", "Feed",
        "Feed me, the CaccaGotchi. food: 0 = meal (filling), 1 = veggies (fiber), 2 = snack (fun, junk).",
        "food", 0, PET_FOOD_COUNT - 1, NULL, 0, 0},
    [PET_ACT_DRINK] = {"drink", "Drink", "Give me a glass of water.", NULL, 0, 0, NULL, 0, 0},
    [PET_ACT_POTTY] = {"potty", "Potty",
        "Take me to the toilet. Works when I need to go; reports the Bristol type of my poop.", NULL, 0, 0, NULL, 0, 0},
    [PET_ACT_FLUSH] = {"flush", "Clean", "Clean up my poops left on the floor.", NULL, 0, 0, NULL, 0, 0},
    [PET_ACT_PLAY] = {"play", "Play", "Play with me. won: rounds won out of 5.", "won", 0, 5, NULL, 0, 0},
    [PET_ACT_MEDICINE] = {"medicine", "Medicine", "Give me medicine. Only helps when I am sick.", NULL, 0, 0, NULL, 0, 0},
    [PET_ACT_LOG_POOP] = {"log_poop", "Log mine",
        "Log my owner's poop (the human's, not mine): Bristol stool scale type (1 = hard lumps ... 4 = ideal ... 7 = liquid) "
        "and weight in 100 g steps (1 = 100 g ... 10 = 1 kg, 0 = unknown). I eat it.",
        "bristol", 1, 7, "weight_hg", 0, PET_POOP_MAX_HG},
};

const pet_action_info_t *pet_action_info(pet_action_t a)
{
    return a < PET_ACT_COUNT ? &ACTIONS[a] : NULL;
}

static pet_result_t res(pet_status_t s, const char *msg)
{
    pet_result_t r = {s, 0, false, msg};
    return r;
}

pet_result_t pet_do(pet_t *p, pet_action_t a, int arg, int64_t now)
{
    return pet_do2(p, a, arg, 0, now);
}

/* The CaccaGotchi eats its owner's poop: 100 g is a decent snack, and the
 * Bristol type decides how good it was. */
static pet_result_t eat_owner_poop(pet_t *p, int type, int hg, char *msg, size_t len)
{
    pet_result_t r = res(PET_OK, msg);
    int grams = hg * 100;
    if (hg == 0) hg = 2; /* weight not given: call it 200 g */
    const char *tip;
    if (p->fullness >= 95) {
        snprintf(msg, len, PET_TR("Pieno! La tengo per dopo.", "Stuffed! Saving it for later."));
        return r;
    }
    float w = (float)hg;
    p->fullness += 7 * w;
    p->gut += 5 * w;
    if (type <= 2) {
        p->fiber += 2 * w;
        p->hydration -= 2 * w;
        tip = PET_TR("Croccante! Ti serve acqua.", "Crunchy! You need water.");
    } else if (type <= 4) {
        p->fiber += 4 * w;
        p->happiness += 2 * w + 8;
        tip = type == 4 ? PET_TR("Perfetta! Fiero di te.", "Perfection! Proud of you.") : PET_TR("Gnam! Da manuale.", "Yum! Textbook stuff.");
    } else if (type == 5) {
        p->fiber += 2 * w;
        p->happiness += w;
        tip = PET_TR("Molle. Mangia più fibre!", "Soft. Eat more fiber!");
    } else {
        p->junk += 4 * w;
        p->hydration += 3 * w;
        tip = PET_TR("Slurp! Bevi, e dottore se dura.", "Slurp! Hydrate, doctor if it lasts.");
    }
    if (grams) snprintf(msg, len, "%d g! %s", grams, tip);
    else snprintf(msg, len, "%s", tip);
    if (p->fullness > 100) {
        p->junk += 5;
        snprintf(msg, len, "BURP. %s", tip);
    }
    return r;
}

/* Someone wants something from the pet while it sleeps. True when it wakes
 * up (this try); otherwise *msg says why not. */
static bool night_try(pet_t *p, int64_t now, const char **msg)
{
    if (!night.tries || now - night.first_try > NIGHT_TRY_WINDOW) {
        night.tries = 0;
        night.first_try = now;
        night.needed = (uint8_t)(2 + rnd(p) % 2);
    }
    night.tries++;
    if (night.tries < night.needed) {
        *msg = night.tries == 1 ? PET_TR("Zzz... fammi dormire.", "Zzz... let me sleep.")
                                : PET_TR("Mmh... ancora 5 minuti...", "Mmh... 5 more minutes...");
        return false;
    }
    night.tries = 0;
    night.awake_until = now + NIGHT_AWAKE_SECS;
    p->asleep = 0;
    p->health = clampf(p->health - NIGHT_WAKE_HEALTH);
    p->happiness = clampf(p->happiness - NIGHT_WAKE_HAPPY);
    *msg = PET_TR("Uffa! Che c'è?\nÈ notte fonda...", "Ugh! What now?\nIt's the dead of night.");
    return true;
}

pet_result_t pet_do2(pet_t *p, pet_action_t a, int arg, int arg2, int64_t now)
{
    static char msg[48];
    const pet_action_info_t *info = pet_action_info(a);
    if (!info) return res(PET_INVALID, PET_TR("Azione sconosciuta.", "Unknown action."));
    if (info->arg_name && (arg < info->arg_min || arg > info->arg_max))
        return res(PET_INVALID, PET_TR("Valore non valido.", "Bad argument."));
    if (info->arg2_name && (arg2 < info->arg2_min || arg2 > info->arg2_max))
        return res(PET_INVALID, PET_TR("Valore non valido.", "Bad argument."));

    pet_update(p, now);

    if (a == PET_ACT_LOG_POOP) {
        /* the human can always log, even when there is no pet to feed */
        log_poop(p, now, arg, PET_POOP_OWNER, arg2);
        p->owner_logs++;
        if (p->stage == PET_STAGE_EGG || p->stage == PET_STAGE_GONE)
            return res(PET_OK, PET_TR("Annotata. Nessuno la mangia...", "Logged. Nobody to eat it..."));
        p->happiness += 5;
        pet_result_t r = eat_owner_poop(p, arg, arg2, msg, sizeof msg);
        p->fullness = clampf(p->fullness);
        p->hydration = clampf(p->hydration);
        p->fiber = clampf(p->fiber);
        p->junk = clampf(p->junk);
        p->happiness = clampf(p->happiness);
        if (p->gut > 100) p->gut = 100;
        return r;
    }

    if (p->stage == PET_STAGE_EGG) return res(PET_INVALID, PET_TR("Sono ancora un uovo!", "I'm still an egg!"));
    if (p->stage == PET_STAGE_GONE) return res(PET_INVALID, PET_TR("Finito nello scarico...", "Gone down the drain..."));

    if (p->asleep && a != PET_ACT_FLUSH) { /* cleaning the floor doesn't need it awake */
        /* the try that wakes it is spent on waking it: it listens to the
         * next one */
        const char *why;
        night_try(p, now, &why);
        return res(PET_REFUSED, why);
    }
    /* looked after at night: stays up a while longer */
    if (now < night.awake_until) night.awake_until = now + NIGHT_AWAKE_SECS;

    pet_result_t r = res(PET_OK, "");
    switch (a) {
    case PET_ACT_FEED:
        if (p->fullness >= 95 && arg != PET_FOOD_SNACK) return res(PET_REFUSED, PET_TR("Sono pieno!", "I'm stuffed!"));
        if (arg == PET_FOOD_MEAL) {
            p->fullness += 30; p->gut += 30; p->fiber += 8; p->happiness += 3;
            r.msg = PET_TR("Gnam! Pasta!", "Yum! Pasta!");
        } else if (arg == PET_FOOD_VEGGIES) {
            p->fullness += 15; p->gut += 20; p->fiber += 35; p->happiness -= 4;
            r.msg = PET_TR("Bleah, broccoli... va be'.", "Ew, broccoli... fine.");
        } else {
            p->fullness += 10; p->gut += 10; p->junk += 25; p->happiness += 12;
            r.msg = PET_TR("Patatine! Crunch crunch!", "Chips! Crunch crunch!");
        }
        if (p->fullness > 100) { p->junk += 10; r.msg = PET_TR("BURP. Troppo!", "BURP. Too much!"); }
        break;
    case PET_ACT_DRINK:
        if (p->hydration >= 95) return res(PET_REFUSED, PET_TR("Non ho sete.", "Not thirsty."));
        p->hydration += 30;
        r.msg = "Glug glug glug!";
        break;
    case PET_ACT_POTTY:
        if (p->bowel < BOWEL_MIN_POTTY) {
            p->happiness -= 2;
            r = res(PET_REFUSED, PET_TR("Non esce niente...", "Nothing comes out..."));
            break;
        }
        r.bristol = bristol_for(p);
        log_poop(p, now, r.bristol, PET_POOP_TOILET, 0);
        p->toilet_poops++;
        p->bowel = 0;
        p->happiness += 8;
        if (r.bristol == 4) {
            r.golden = true;
            p->golden_poops++;
            p->happiness += 5;
            r.msg = PET_TR("CACCA D'ORO! Perfetta!", "GOLDEN POOP! Perfect!");
        } else if (r.bristol <= 2) {
            r.msg = PET_TR("Ngh... che dura! Acqua?", "Ngh... so hard! Water?");
        } else if (r.bristol == 3) {
            r.msg = PET_TR("Niente male!", "Pretty good one!");
        } else if (r.bristol == 5) {
            r.msg = PET_TR("Un po' molle. Verdure?", "Bit soft. Veggies?");
        } else {
            r.msg = PET_TR("Splash! Troppo cibo spazzatura?", "Splash! Too much junk?");
        }
        break;
    case PET_ACT_FLUSH:
        if (!p->floor_poops) return res(PET_REFUSED, PET_TR("Già pulitissimo!", "Already spotless!"));
        p->floor_poops = 0;
        p->happiness += 5;
        r.msg = PET_TR("Pulito che brilla!", "Sparkling clean!");
        break;
    case PET_ACT_PLAY:
        p->happiness += 4 + 4 * arg;
        p->fullness -= 5;
        p->hydration -= 5;
        p->bowel += 8; /* jiggles things along */
        r.msg = arg >= 3 ? PET_TR("Ho vinto! Ancora, ancora!", "I win! Again, again!") : PET_TR("Sei troppo forte!", "You're too good!");
        break;
    case PET_ACT_MEDICINE:
        if (!p->sick) {
            p->happiness -= 3;
            return res(PET_REFUSED, PET_TR("Non sono malato!", "I'm not sick!"));
        }
        p->sick = 0;
        p->health += 30;
        p->happiness -= 8;
        r.msg = PET_TR("Bleah! Sto meglio.", "Bleh! Feeling better.");
        break;
    default:
        return res(PET_INVALID, PET_TR("Azione sconosciuta.", "Unknown action."));
    }
    p->fullness = clampf(p->fullness);
    p->hydration = clampf(p->hydration);
    p->fiber = clampf(p->fiber);
    p->junk = clampf(p->junk);
    p->happiness = clampf(p->happiness);
    p->health = clampf(p->health);
    if (p->gut > 100) p->gut = 100;
    return r;
}

int pet_status_json(const pet_t *p, int64_t now, char *buf, size_t len)
{
    static const char *moods[] = {"happy", "ok", "sad", "hungry", "thirsty", "needs_potty", "sick", "sleeping"};
    const pet_poop_t *last = NULL;
    for (int i = 0; i < p->log_count; i++) {
        const pet_poop_t *e = pet_log_get(p, i);
        if (e->where != PET_POOP_OWNER) { last = e; break; }
    }
    return snprintf(buf, len,
        "{\"name\":\"%s\",\"stage\":\"%s\",\"age_days\":%u,\"mood\":\"%s\",\"asleep\":%s,\"sick\":%s,"
        "\"fullness\":%d,\"hydration\":%d,\"fiber\":%d,\"happiness\":%d,\"health\":%d,"
        "\"needs_potty\":%s,\"floor_poops\":%d,\"golden_poops\":%u,\"last_bristol\":%d}",
        p->name, pet_stage_name((pet_stage_t)p->stage), (unsigned)pet_age_days(p, now),
        moods[pet_mood(p)], p->asleep ? "true" : "false", p->sick ? "true" : "false",
        (int)p->fullness, (int)p->hydration, (int)p->fiber, (int)p->happiness, (int)p->health,
        p->bowel >= BOWEL_URGENT ? "true" : "false", p->floor_poops, (unsigned)p->golden_poops,
        last ? last->bristol : 0);
}
