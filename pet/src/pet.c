/* CaccaGotchi pet core. See pet.h. */
#include "pet.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

/* ---- tuning (per hour unless noted) ---- */
#define HATCH_SECS        120     /* egg -> baby */
#define KID_DAYS          1
#define ADULT_DAYS        3
#define STEP_SECS         60      /* simulation granularity */
#define MAX_CATCHUP_SECS  (14 * 86400)
#define BACK_EVENT_SECS   3600      /* off for longer: the pet says it is back */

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

/* Joy: below BORED it asks to play, and may turn down proper food (snacks are
 * always welcome); near zero it slowly loses health, slower than any neglect. */
#define JOY_BORED         20.0f
#define JOY_MISERABLE     10.0f
#define JOY_HEALTH_LOSS   0.75f

/* A perfect poop (Bristol 4) is golden one time in GOLD_ODDS, and only from a
 * happy, healthy pet. After GOLD_SURE perfect ones in a row it always is. */
#define GOLD_ODDS         4
#define GOLD_SURE         8
#define GOLD_JOY          60.0f
#define GOLD_HEALTH       80.0f

/* Woken at night: the first try is refused, the 2nd or 3rd within
 * NIGHT_TRY_WINDOW wakes it, grumpy and a little worse for it. It stays up
 * while it is being looked after and falls back asleep after NIGHT_AWAKE_SECS
 * without any action. */
#define NIGHT_TRY_WINDOW  (5 * 60)
#define NIGHT_AWAKE_SECS  (10 * 60)
#define NIGHT_WAKE_HEALTH 3.0f
#define NIGHT_WAKE_HAPPY  10.0f

enum { WARN_POTTY = 1, WARN_HUNGRY = 2, WARN_THIRSTY = 4, WARN_BORED = 8 };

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

/* Time that passed without the pet living it (switched off, clock corrected).
 * RAM only, like the night. */
static struct {
    bool check;  /* the next update may find such a gap */
    bool booted; /* ...because the pet was just loaded */
    int64_t away;
} off;

int64_t pet_away_secs(void) { return off.away; }

void pet_clock_jumped(void) { off.check = true; }

/* Move the pet's life to `now` without living the time in between. */
static void skip_to(pet_t *p, int64_t now)
{
    int64_t gap = now - p->last_update;
    p->born += gap;
    if (p->hatched) p->hatched += gap;
    p->last_update = now;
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

static void log_poop(pet_t *p, int64_t t, int bristol, pet_poop_where_t where, bool golden)
{
    pet_poop_t *e = &p->log[p->log_head];
    e->time = t;
    e->bristol = (uint8_t)bristol;
    e->where = (uint8_t)where;
    e->weight_hg = 0;
    e->golden = golden;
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
    off.check = off.booted = false;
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

/* ---- saving ---- */

#define KIND_PET   0x32544550u /* "PET2" */
#define KIND_DIARY 0x31414944u /* "DIA1" */

typedef struct {
    uint32_t kind;
    uint32_t len;
    uint32_t crc; /* of the data */
} save_header_t;

/* Nothing after the last field: a longer pet_t can then be told from a
 * shorter one by its size alone. */
typedef char pet_t_has_no_tail_padding[
    offsetof(pet_t, reserved) + sizeof(((pet_t *)0)->reserved) == sizeof(pet_t) ? 1 : -1];

static uint32_t crc32(const void *data, size_t len)
{
    const uint8_t *b = (const uint8_t *)data;
    uint32_t c = 0xFFFFFFFFu;
    while (len--) {
        c ^= *b++;
        for (int i = 0; i < 8; i++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}

size_t pet_pack(uint32_t kind, const void *data, size_t data_len, void *buf, size_t cap)
{
    save_header_t h = {kind, (uint32_t)data_len, crc32(data, data_len)};
    if (cap < sizeof h + data_len) return 0;
    memcpy(buf, &h, sizeof h);
    memcpy((uint8_t *)buf + sizeof h, data, data_len);
    return sizeof h + data_len;
}

size_t pet_unpack(uint32_t kind, const void *buf, size_t len, void *out, size_t out_len)
{
    save_header_t h;
    if (len < sizeof h) return 0;
    memcpy(&h, buf, sizeof h);
    const uint8_t *data = (const uint8_t *)buf + sizeof h;
    if (h.kind != kind || h.len != len - sizeof h || h.crc != crc32(data, h.len)) return 0;
    size_t n = h.len < out_len ? h.len : out_len;
    memset(out, 0, out_len);
    memcpy(out, data, n);
    return n;
}

size_t pet_save(const pet_t *p, void *buf, size_t cap)
{
    return pet_pack(KIND_PET, p, sizeof *p, buf, cap);
}

/* Version 1 was the bare struct up to `holiday`, with the owner's poops mixed
 * into the pet's log. */
#define V1_SIZE 376 /* sizeof(pet_t) then, on every target */

static bool load_v1(pet_t *p, const void *data, size_t len)
{
    pet_t old;
    if (len != V1_SIZE) return false;
    memset(&old, 0, sizeof old);
    memcpy(&old, data, offsetof(pet_t, holiday));
    if (old.magic != PET_SAVE_MAGIC || old.version != PET_SAVE_VERSION || old.size != V1_SIZE) return false;
    if (old.log_head >= PET_LOG_LEN || old.log_count > PET_LOG_LEN || old.stage > PET_STAGE_GONE) return false;
    *p = old;
    memset(p->log, 0, sizeof p->log);
    p->log_head = p->log_count = 0;
    bool to_diary = pet_diary_count() == 0;
    for (int i = old.log_count - 1; i >= 0; i--) { /* oldest first */
        const pet_poop_t *e = pet_log_get(&old, i);
        if (e->where != PET_POOP_OWNER)
            log_poop(p, e->time, e->bristol, (pet_poop_where_t)e->where, e->bristol == 4 && e->where == PET_POOP_TOILET);
        else if (to_diary)
            pet_diary_add(e->time, e->bristol, e->weight_hg);
    }
    return true;
}

bool pet_load(pet_t *p, const void *data, size_t len)
{
    pet_t in;
    if (pet_unpack(KIND_PET, data, len, &in, sizeof in)) {
        if (in.magic != PET_SAVE_MAGIC || in.log_head >= PET_LOG_LEN || in.log_count > PET_LOG_LEN ||
            in.stage > PET_STAGE_GONE)
            return false;
        *p = in;
    } else if (!load_v1(p, data, len)) {
        return false;
    }
    p->size = (uint16_t)sizeof(pet_t);
    p->name[PET_NAME_LEN - 1] = '\0';
    p->ev_head = p->ev_count = 0;
    night_reset();
    off.check = off.booted = true;
    return true;
}

/* ---- the owner's diary ---- */

static struct {
    uint16_t head, count;
    pet_diary_entry_t e[PET_DIARY_LEN]; /* ring buffer, newest at head-1 */
} diary;

void pet_diary_clear(void) { memset(&diary, 0, sizeof diary); }

int pet_diary_count(void) { return diary.count; }

void pet_diary_add(int64_t t, int bristol, int weight_hg)
{
    pet_diary_entry_t *e = &diary.e[diary.head];
    memset(e, 0, sizeof *e);
    e->time = t < PET_MIN_VALID_TIME ? 0 : (uint32_t)t;
    e->bristol = (uint8_t)bristol;
    e->weight_hg = (uint8_t)weight_hg;
    diary.head = (uint16_t)((diary.head + 1) % PET_DIARY_LEN);
    if (diary.count < PET_DIARY_LEN) diary.count++;
}

const pet_diary_entry_t *pet_diary_get(int i)
{
    if (i < 0 || i >= diary.count) return NULL;
    return &diary.e[(diary.head + PET_DIARY_LEN - 1 - i) % PET_DIARY_LEN];
}

void pet_diary_stats(int64_t now, int days, pet_diary_stats_t *out)
{
    memset(out, 0, sizeof *out);
    int sum = 0;
    for (int i = 0; i < diary.count; i++) {
        const pet_diary_entry_t *e = pet_diary_get(i);
        if (!e->time) continue;
        if ((int64_t)e->time > out->last) out->last = e->time;
        if ((int64_t)e->time <= now - (int64_t)days * 86400) continue;
        out->count++;
        out->by_type[e->bristol & 7]++;
        sum += e->bristol;
    }
    if (out->count) out->avg_type_x10 = (sum * 10 + out->count / 2) / out->count;
}

size_t pet_diary_save(void *buf, size_t cap)
{
    /* oldest first and only what is used, so a short diary is a small save */
    static pet_diary_entry_t out[PET_DIARY_LEN];
    int n = diary.count;
    for (int i = 0; i < n; i++) out[i] = *pet_diary_get(n - 1 - i);
    return pet_pack(KIND_DIARY, out, (size_t)n * sizeof out[0], buf, cap);
}

bool pet_diary_load(const void *data, size_t len)
{
    static pet_diary_entry_t in[PET_DIARY_LEN];
    size_t n = pet_unpack(KIND_DIARY, data, len, in, sizeof in) / sizeof in[0];
    if (!n) return false;
    pet_diary_clear();
    for (size_t i = 0; i < n; i++)
        if (in[i].bristol >= 1 && in[i].bristol <= 7) pet_diary_add(in[i].time, in[i].bristol, in[i].weight_hg);
    return true;
}

/* snprintf at buf + n, never past the end; returns the new length. */
#define APPEND(...) \
    do { \
        if (n < (int)len) n += snprintf(buf + n, len - (size_t)n, __VA_ARGS__); \
    } while (0)

int pet_diary_json(int64_t now, int utc_offset_min, int days, char *buf, size_t len)
{
    enum { LATEST = 12 };
    pet_diary_stats_t s;
    int n = 0;
    pet_diary_stats(now, days, &s);
    APPEND("{\"days\":%d,\"count\":%d,\"average_type\":%d.%d,\"by_type\":{", days, s.count, s.avg_type_x10 / 10,
           s.avg_type_x10 % 10);
    for (int i = 1; i <= 7; i++) APPEND("%s\"%d\":%d", i > 1 ? "," : "", i, s.by_type[i]);
    APPEND("},\"hours_since_last\":%d,\"latest\":[", s.last && now >= s.last ? (int)((now - s.last) / 3600) : -1);
    for (int i = 0; i < LATEST && i < diary.count; i++) {
        const pet_diary_entry_t *e = pet_diary_get(i);
        int y, mo, d, h, mi;
        pet_local_date((int64_t)e->time, utc_offset_min, &y, &mo, &d, &h, &mi);
        if (e->time) APPEND("%s{\"when\":\"%04d-%02d-%02d %02d:%02d\"", i ? "," : "", y, mo, d, h, mi);
        else APPEND("%s{\"when\":\"unknown\"", i ? "," : "");
        APPEND(",\"bristol\":%d", e->bristol);
        if (e->weight_hg) APPEND(",\"grams\":%d", e->weight_hg * 100);
        APPEND("}");
    }
    APPEND("]}");
    return n;
}

/* Days to a calendar date (Howard Hinnant's civil_from_days). */
void pet_local_date(int64_t t, int utc_offset_min, int *year, int *month, int *day, int *hour, int *minute)
{
    t += (int64_t)utc_offset_min * 60;
    int64_t days = t / 86400, s = t % 86400;
    if (s < 0) { s += 86400; days--; }
    *hour = (int)(s / 3600);
    *minute = (int)(s / 60 % 60);
    days += 719468;
    int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    unsigned doe = (unsigned)(days - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    *day = (int)(doy - (153 * mp + 2) / 5 + 1);
    *month = (int)(mp < 10 ? mp + 3 : mp - 9);
    *year = (int)(yoe + era * 400) + (*month <= 2);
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

void pet_hatch(pet_t *p, int64_t now)
{
    if (p->stage != PET_STAGE_EGG) return;
    p->stage = PET_STAGE_BABY;
    p->hatched = now;
    night.awake_until = now + NIGHT_AWAKE_SECS; /* born at night: up for a first look around */
    push_event(p, PET_EV_HATCHED);
}

static void step(pet_t *p, int64_t t, float dt_s)
{
    if (p->stage == PET_STAGE_GONE) return;
    if (p->stage == PET_STAGE_EGG) {
        if (t - p->born >= HATCH_SECS) pet_hatch(p, t);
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
        log_poop(p, t, b, PET_POOP_FLOOR, false);
        push_event(p, PET_EV_ACCIDENT);
    }
    warn_once(p, p->bowel >= BOWEL_URGENT, WARN_POTTY, PET_EV_NEEDS_POTTY);
    warn_once(p, p->fullness < 20, WARN_HUNGRY, PET_EV_HUNGRY);
    warn_once(p, p->hydration < 20, WARN_THIRSTY, PET_EV_THIRSTY);
    warn_once(p, p->happiness < JOY_BORED, WARN_BORED, PET_EV_BORED);

    /* health lost per hour; full neglect takes about a day to get sick and
     * another to go down the drain, so a day at work is survivable */
    float bad = 0;
    if (p->fullness < 10) bad += 1.5f;
    if (p->hydration < 10) bad += 2.0f;
    bad += 0.75f * p->floor_poops;
    if (p->junk > 70) bad += 0.5f;
    if (p->sick) bad += 1.0f;
    if (p->bowel >= BOWEL_URGENT && p->hydration < 25) bad += 0.5f; /* constipated */
    /* never played with: only counts when nothing worse is going on */
    if (bad == 0 && p->happiness < JOY_MISERABLE) bad = JOY_HEALTH_LOSS;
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
        if (p->hatched) p->hatched = now;
        return;
    }
    int64_t gap = now - p->last_update;
    /* a clock set back (summer time, a wrong clock put right): go on from there
     * rather than stand still until it catches up */
    bool skip = p->holiday || gap < -120;
    bool back = false;
    if (off.check) {
        if (gap > STEP_SECS && !p->holiday) {
            skip = true;
            back = off.booted && gap > BACK_EVENT_SECS;
        }
        off.check = off.booted = false;
    }
    if (skip) {
        skip_to(p, now);
        if (p->holiday || p->stage == PET_STAGE_GONE) return;
        if (back) {
            off.away = gap;
            push_event(p, PET_EV_BACK);
        }
        /* live the last minute, so that it is asleep if this is the night */
        p->last_update -= STEP_SECS;
        gap = STEP_SECS;
    }
    if (gap <= 0) return;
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

void pet_set_holiday(pet_t *p, bool on, int64_t now)
{
    if (p->stage == PET_STAGE_GONE || on == (bool)p->holiday) return;
    pet_update(p, now); /* live up to now, or skip the holiday */
    p->holiday = on;
    p->asleep = 0;
}

pet_mood_t pet_mood(const pet_t *p)
{
    if (p->holiday) return PET_MOOD_OK;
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
        pet_diary_add(now, arg, arg2);
        p->owner_logs++;
        if (p->holiday) return res(PET_OK, PET_TR("Annotata! Io sono dalla nonna.", "Logged! I'm at grandma's."));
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

    if (p->holiday) return res(PET_REFUSED, PET_TR("Sono dalla nonna!", "I'm at grandma's!"));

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
        if (p->happiness < JOY_BORED && arg != PET_FOOD_SNACK && p->fullness >= 20 && rnd(p) % 3 == 0)
            return res(PET_REFUSED, PET_TR("Uffa... prima giochiamo?", "Meh... play with me first?"));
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
        bool happy = p->happiness >= GOLD_JOY && p->health >= GOLD_HEALTH;
        if (r.bristol == 4) {
            if (p->perfect_run < 255) p->perfect_run++;
            r.golden = happy && (p->perfect_run >= GOLD_SURE || rnd(p) % GOLD_ODDS == 0);
        }
        log_poop(p, now, r.bristol, PET_POOP_TOILET, r.golden);
        p->toilet_poops++;
        p->bowel = 0;
        p->happiness += 8;
        if (r.bristol == 4 && !r.golden) {
            r.msg = happy ? PET_TR("Perfetta! Per l'oro ci vuole fortuna.", "Perfect! Gold takes some luck.")
                          : PET_TR("Perfetta! Ma l'oro lo faccio solo da felice.", "Perfect! But I only make gold when happy.");
        } else if (r.golden) {
            p->perfect_run = 0;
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
    const pet_poop_t *last = pet_log_get(p, 0);
    return snprintf(buf, len,
        "{\"name\":\"%s\",\"stage\":\"%s\",\"age_days\":%u,\"mood\":\"%s\",\"asleep\":%s,\"sick\":%s,"
        "\"fullness\":%d,\"hydration\":%d,\"fiber\":%d,\"happiness\":%d,\"health\":%d,"
        "\"needs_potty\":%s,\"floor_poops\":%d,\"golden_poops\":%u,\"last_bristol\":%d,\"on_holiday\":%s}",
        p->name, pet_stage_name((pet_stage_t)p->stage), (unsigned)pet_age_days(p, now),
        moods[pet_mood(p)], p->asleep ? "true" : "false", p->sick ? "true" : "false",
        (int)p->fullness, (int)p->hydration, (int)p->fiber, (int)p->happiness, (int)p->health,
        p->bowel >= BOWEL_URGENT ? "true" : "false", p->floor_poops, (unsigned)p->golden_poops,
        last ? last->bristol : 0, p->holiday ? "true" : "false");
}
