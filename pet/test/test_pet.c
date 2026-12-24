/* Mechanics tests for the pet core. Build and run:
 *   cc -I pet/include pet/test/test_pet.c pet/src/pet.c -o test_pet && ./test_pet
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "pet.h"
#include "save_v1.h"

#define HOUR 3600
#define T0 1764991800 /* 2025-12-06 03:30 UTC, i.e. 12:30 at UTC+9 */

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

/* Save and load, like a restart. */
static bool reload(pet_t *q, const pet_t *p)
{
    unsigned char buf[PET_SAVE_MAX];
    size_t n = pet_save(p, buf, sizeof buf);
    return n > 0 && pet_load(q, buf, n);
}

static void hatch(pet_t *p, int64_t *t)
{
    pet_init(p, "Test", *t, 42);
    p->utc_offset_min = 9 * 60; /* daytime for the next hours */
    *t += 180;
    pet_update(p, *t);
}

static void test_hatch(void)
{
    int64_t t = T0;
    pet_t p;
    pet_init(&p, "Test", t, 1);
    p.utc_offset_min = 9 * 60;
    CHECK(p.stage == PET_STAGE_EGG);
    CHECK(pet_do(&p, PET_ACT_FEED, PET_FOOD_MEAL, t).status == PET_INVALID);
    pet_update(&p, t + 200);
    CHECK(p.stage == PET_STAGE_BABY);
    CHECK(pet_next_event(&p) == PET_EV_HATCHED);
}

static void test_neglect_makes_accidents(void)
{
    int64_t t = T0;
    pet_t p;
    hatch(&p, &t);
    /* fed and watered every 2 hours, never taken to the potty */
    for (int i = 0; i < 5; i++) {
        pet_do(&p, PET_ACT_FEED, PET_FOOD_MEAL, t);
        pet_do(&p, PET_ACT_DRINK, 0, t);
        t += 2 * HOUR;
        pet_update(&p, t);
    }
    CHECK(p.floor_poops >= 1);
    CHECK(p.accidents >= 1);
    pet_result_t r = pet_do(&p, PET_ACT_FLUSH, 0, t);
    CHECK(r.status == PET_OK && p.floor_poops == 0);
    CHECK(pet_do(&p, PET_ACT_FLUSH, 0, t).status == PET_REFUSED);
}

/* One trip to the potty after a perfect diet. */
static pet_result_t perfect_potty(pet_t *p, int64_t t, float joy)
{
    p->hydration = 80;
    p->fiber = 60;
    p->junk = 0;
    p->bowel = 50;
    p->happiness = joy;
    p->health = 100;
    return pet_do(p, PET_ACT_POTTY, 0, t);
}

static void test_golden_poops(void)
{
    int64_t t = T0;
    pet_t p;
    hatch(&p, &t);
    /* a good diet is always a 4, gold only now and then, never 8 misses in a row */
    int golden = 0, dry = 0;
    for (int i = 0; i < 400; i++) {
        pet_result_t r = perfect_potty(&p, t, 80);
        CHECK(r.status == PET_OK && r.bristol == 4);
        CHECK(pet_log_get(&p, 0)->bristol == 4 && pet_log_get(&p, 0)->golden == r.golden);
        golden += r.golden;
        dry = r.golden ? 0 : dry + 1;
        CHECK(dry < 8);
    }
    CHECK(golden > 70 && golden < 160 && golden == p.golden_poops);
    /* an unhappy pet makes none, however perfect */
    for (int i = 0; i < 50; i++) CHECK(!perfect_potty(&p, t, 30).golden);
}

static void test_joy_matters(void)
{
    int64_t t = T0;
    pet_t p;
    hatch(&p, &t);
    while (pet_next_event(&p) != PET_EV_NONE) {}
    p.happiness = 0;
    p.fullness = p.hydration = 90;
    float health = p.health;
    t += 2 * HOUR;
    pet_update(&p, t);
    CHECK(pet_next_event(&p) == PET_EV_BORED);
    CHECK(p.health < health && p.health > health - 3); /* slowly */

    /* it may turn down a meal, never a snack, nor any food when really hungry */
    int refused = 0;
    for (int i = 0; i < 60; i++) {
        p.happiness = 0; p.fullness = 50;
        refused += pet_do(&p, PET_ACT_FEED, PET_FOOD_MEAL, t).status == PET_REFUSED;
        p.happiness = 0; p.fullness = 50;
        CHECK(pet_do(&p, PET_ACT_FEED, PET_FOOD_SNACK, t).status == PET_OK);
        p.happiness = 0; p.fullness = 5;
        CHECK(pet_do(&p, PET_ACT_FEED, PET_FOOD_MEAL, t).status == PET_OK);
    }
    CHECK(refused > 5 && refused < 40);
}

/* Fed, watered and taken to the potty, for `days`, with or without games. */
static void care(pet_t *p, int64_t *t, int days, bool play)
{
    for (int i = 0; i < days * 96; i++) {
        *t += 900;
        pet_update(p, *t);
        if (p->asleep || p->stage == PET_STAGE_GONE) continue;
        if (p->fullness < 60) pet_do(p, PET_ACT_FEED, i % 2, *t);
        if (p->hydration < 60) pet_do(p, PET_ACT_DRINK, 0, *t);
        if (p->bowel > 60) pet_do(p, PET_ACT_POTTY, 0, *t);
        if (play && p->happiness < 60) pet_do(p, PET_ACT_PLAY, 3, *t);
    }
}

static void test_two_weeks(void)
{
    int64_t t = T0;
    pet_t p;
    hatch(&p, &t);
    care(&p, &t, 14, true);
    CHECK(p.stage == PET_STAGE_ADULT && !p.sick && p.health > 90);
    CHECK(p.golden_poops >= 2 && p.golden_poops <= p.toilet_poops / 2);
    t = T0;
    hatch(&p, &t);
    care(&p, &t, 14, false);
    CHECK(p.sick || p.stage == PET_STAGE_GONE || p.health < 60); /* never played with */
}

static void test_dehydration_gives_hard_poop(void)
{
    int64_t t = T0;
    pet_t p;
    hatch(&p, &t);
    p.hydration = 5;
    p.fiber = 5;
    p.bowel = 50;
    pet_result_t r = pet_do(&p, PET_ACT_POTTY, 0, t);
    CHECK(r.status == PET_OK && r.bristol <= 2);
}

static void test_potty_needs_something(void)
{
    int64_t t = T0;
    pet_t p;
    hatch(&p, &t);
    p.bowel = 0;
    CHECK(pet_do(&p, PET_ACT_POTTY, 0, t).status == PET_REFUSED);
}

static void test_sickness_and_medicine(void)
{
    int64_t t = T0;
    pet_t p;
    hatch(&p, &t);
    CHECK(pet_do(&p, PET_ACT_MEDICINE, 0, t).status == PET_REFUSED);
    p.health = 37;
    p.floor_poops = 4;
    t += 2 * HOUR;
    pet_update(&p, t);
    CHECK(p.sick);
    CHECK(pet_mood(&p) == PET_MOOD_SICK);
    CHECK(pet_do(&p, PET_ACT_MEDICINE, 0, t).status == PET_OK);
    CHECK(!p.sick);
}

static void test_total_neglect_is_gone(void)
{
    int64_t t = T0;
    pet_t p;
    hatch(&p, &t);
    t += 12 * HOUR;
    pet_update(&p, t);
    CHECK(p.stage != PET_STAGE_GONE); /* a day at work is fine */
    t += 5 * 86400;
    pet_update(&p, t);
    CHECK(p.stage == PET_STAGE_GONE);
    CHECK(pet_do(&p, PET_ACT_DRINK, 0, t).status == PET_INVALID);
}

static void test_sleeps_at_night(void)
{
    int64_t t = T0;
    pet_t p;
    hatch(&p, &t);
    CHECK(!p.asleep);
    t += 10 * HOUR; /* 22:30 local */
    pet_update(&p, t);
    CHECK(p.asleep);
    CHECK(pet_do(&p, PET_ACT_PLAY, 3, t).status == PET_REFUSED);
}

static void test_night_wake_up(void)
{
    int64_t t = T0;
    pet_t p;
    hatch(&p, &t);
    t += 10 * HOUR; /* 22:33 local, a baby sleeps from 20:00 */
    pet_update(&p, t);
    CHECK(p.asleep);
    while (pet_next_event(&p) != PET_EV_NONE) {}
    float health = p.health, happy = p.happiness, hydration = p.hydration;

    /* first try: refused, nothing changes */
    pet_result_t r = pet_do(&p, PET_ACT_DRINK, 0, t);
    CHECK(r.status == PET_REFUSED && p.asleep);
    CHECK(p.hydration == hydration && p.health == health);
    CHECK(!pet_woken_at_night(&p, t));

    /* wakes on the 2nd or 3rd try, and that try only wakes it */
    int tries = 1;
    while (p.asleep && tries < 5) {
        t += 30;
        r = pet_do(&p, PET_ACT_DRINK, 0, t);
        CHECK(r.status == PET_REFUSED);
        tries++;
    }
    CHECK(!p.asleep);
    CHECK(tries == 2 || tries == 3);
    CHECK(pet_woken_at_night(&p, t));
    CHECK(p.health < health && p.health >= health - 3.5f); /* a small hit */
    CHECK(p.happiness < happy);
    CHECK(p.hydration <= hydration); /* the waking try didn't give the water */
    CHECK(pet_mood(&p) != PET_MOOD_SLEEPING);
    CHECK(pet_next_event(&p) == PET_EV_NONE); /* no "good morning" */

    /* awake now: actions work, and keep it up */
    t += 60;
    CHECK(pet_do(&p, PET_ACT_DRINK, 0, t).status == PET_OK);
    t += 9 * 60;
    pet_update(&p, t);
    CHECK(!p.asleep); /* 9 min after the last action */
    CHECK(pet_do(&p, PET_ACT_FEED, PET_FOOD_MEAL, t).status == PET_OK);

    /* left alone 10 minutes: back to sleep */
    t += 11 * 60;
    pet_update(&p, t);
    CHECK(p.asleep);
    CHECK(pet_next_event(&p) == PET_EV_FELL_ASLEEP);
    CHECK(!pet_woken_at_night(&p, t));

    /* tries far apart don't add up */
    t += HOUR;
    pet_update(&p, t);
    for (int i = 0; i < 4; i++) {
        CHECK(pet_do(&p, PET_ACT_DRINK, 0, t).status == PET_REFUSED);
        t += 6 * 60;
        pet_update(&p, t);
    }
    CHECK(p.asleep);

    /* cleaning works without waking it */
    p.floor_poops = 1;
    CHECK(pet_do(&p, PET_ACT_FLUSH, 0, t).status == PET_OK && p.asleep);

    /* morning comes as usual */
    t += 10 * HOUR; /* about 09:00 */
    pet_update(&p, t);
    CHECK(!p.asleep);
    CHECK(pet_do(&p, PET_ACT_DRINK, 0, t).status != PET_REFUSED || p.hydration >= 95);
}

static void test_night_tries_vary(void)
{
    int seen[6] = {0};
    for (uint32_t seed = 1; seed <= 60; seed++) {
        int64_t t = T0;
        pet_t p;
        pet_init(&p, "Test", t, seed);
        p.utc_offset_min = 9 * 60;
        t += 180;
        pet_update(&p, t);
        t += 10 * HOUR;
        pet_update(&p, t);
        int tries = 0;
        while (p.asleep && tries < 5) {
            pet_do(&p, PET_ACT_DRINK, 0, t);
            tries++;
        }
        seen[tries]++;
    }
    CHECK(seen[2] > 0 && seen[3] > 0);
    CHECK(seen[2] + seen[3] == 60);
}

/* The night state is RAM only: the save keeps its size, and a reloaded pet
 * that was woken goes back to sleep. */
static void test_night_wake_not_saved(void)
{
    int64_t t = T0;
    pet_t p, q;
    hatch(&p, &t);
    t += 10 * HOUR;
    pet_update(&p, t);
    for (int i = 0; i < 3 && p.asleep; i++) pet_do(&p, PET_ACT_DRINK, 0, t + i);
    CHECK(!p.asleep);
    CHECK(reload(&q, &p)); /* like a reboot */
    pet_update(&q, t + 120);
    CHECK(q.asleep);
}

static void test_owner_log_and_args(void)
{
    int64_t t = T0;
    pet_t p;
    hatch(&p, &t);
    pet_diary_clear();
    CHECK(pet_do(&p, PET_ACT_LOG_POOP, 0, t).status == PET_INVALID);
    CHECK(pet_do(&p, PET_ACT_LOG_POOP, 8, t).status == PET_INVALID);
    CHECK(pet_do(&p, PET_ACT_LOG_POOP, 4, t).status == PET_OK);
    CHECK(p.owner_logs == 1);
    CHECK(pet_diary_count() == 1 && p.log_count == 0); /* not among the pet's */
    for (int a = 0; a < PET_ACT_COUNT; a++) CHECK(pet_action_info((pet_action_t)a)->name != NULL);
}

static void test_diary(void)
{
    static unsigned char buf[PET_SAVE_MAX];
    pet_diary_stats_t s;
    pet_t p;
    int64_t t = T0;
    pet_diary_clear();
    hatch(&p, &t);
    CHECK(pet_diary_get(0) == NULL);
    /* 14 days of one a day all stay, however much the pet poops */
    for (int d = 0; d < 14; d++) {
        for (int i = 0; i < 4; i++) perfect_potty(&p, t, 80);
        CHECK(pet_do2(&p, PET_ACT_LOG_POOP, d < 7 ? 2 : 4, 3, t).status == PET_OK);
        t += 86400;
        pet_update(&p, t);
    }
    CHECK(pet_diary_count() == 14);
    pet_diary_stats(t, 30, &s);
    CHECK(s.count == 14 && s.by_type[2] == 7 && s.by_type[4] == 7 && s.avg_type_x10 == 30);
    pet_diary_stats(t - 1, 7, &s);
    CHECK(s.count == 7 && s.avg_type_x10 == 40 && s.last == t - 86400);
    /* a new egg keeps it, a save brings it back */
    pet_init(&p, "Test", t, 1);
    CHECK(pet_diary_count() == 14);
    size_t n = pet_diary_save(buf, sizeof buf);
    pet_diary_clear();
    CHECK(n && pet_diary_load(buf, n) && pet_diary_count() == 14 && pet_diary_get(0)->weight_hg == 3);
    buf[n / 2] ^= 1;
    CHECK(!pet_diary_load(buf, n) && pet_diary_count() == 14);
    /* full: the oldest go, and it still fits the buffer */
    for (int i = 0; i < PET_DIARY_LEN + 5; i++) pet_diary_add(t + i, 1 + i % 7, 10);
    CHECK(pet_diary_count() == PET_DIARY_LEN && pet_diary_get(PET_DIARY_LEN - 1)->time == t + 5);
    CHECK(pet_diary_save(buf, sizeof buf) > 0);
    static char json[1536];
    int len = pet_diary_json(t, 60, 180, json, sizeof json);
    CHECK(len > 0 && len < (int)sizeof json && json[len - 1] == '}');
    CHECK(strstr(json, "\"count\":180") != NULL);
    char small[100];
    pet_diary_json(t, 60, 180, small, sizeof small); /* must not write past it */
    pet_diary_clear();
    CHECK(pet_diary_save(buf, sizeof buf) > 0);
    int y, mo, d, h, mi;
    pet_local_date(T0, 60, &y, &mo, &d, &h, &mi);
    CHECK(y == 2025 && mo == 12 && d == 6 && h == 4 && mi == 30);
    pet_local_date(1835395200, 0, &y, &mo, &d, &h, &mi); /* a leap day */
    CHECK(y == 2028 && mo == 2 && d == 29 && h == 0);
}

static void test_hatch_now(void)
{
    /* a gift opened in the evening: the baby is up for a moment, then sleeps */
    int64_t t = T0 + 9 * HOUR; /* 21:30 */
    pet_t p;
    pet_init(&p, "Test", t, 42);
    p.utc_offset_min = 9 * 60;
    pet_hatch(&p, t + 6);
    pet_hatch(&p, t + 7);
    CHECK(pet_next_event(&p) == PET_EV_HATCHED && pet_next_event(&p) == PET_EV_NONE);
    pet_update(&p, t + 300);
    CHECK(p.stage == PET_STAGE_BABY && !p.asleep);
    pet_update(&p, t + 900);
    CHECK(p.asleep);

    /* no clock yet, as when it starts without Wi-Fi: zero days old once it is set */
    pet_init(&p, "Test", 20, 42);
    pet_hatch(&p, 26);
    pet_update(&p, T0);
    pet_update(&p, T0 + 60);
    CHECK(p.stage == PET_STAGE_BABY && pet_age_days(&p, T0 + 60) == 0);
}

static void test_time_off_is_skipped(void)
{
    int64_t t = T0;
    pet_t p, q;
    hatch(&p, &t);
    pet_do(&p, PET_ACT_FEED, PET_FOOD_MEAL, t);
    while (pet_next_event(&p) != PET_EV_NONE) {}
    float fullness = p.fullness;
    uint32_t age = pet_age_days(&p, t);

    /* switched off for 10 days: as it was, no older, and it says so */
    CHECK(reload(&q, &p));
    pet_update(&q, 100); /* no clock yet */
    int64_t back = t + 10 * 86400;
    pet_update(&q, back);
    CHECK(q.stage == PET_STAGE_BABY && !q.sick && q.fullness > fullness - 1);
    CHECK(pet_age_days(&q, back) == age && q.last_update == back);
    CHECK(pet_next_event(&q) == PET_EV_BACK && pet_away_secs() == 10 * 86400);
    /* from then on time counts again */
    pet_update(&q, back + 5 * 86400);
    CHECK(q.stage == PET_STAGE_GONE);

    /* off during the day, on at night: asleep at once */
    CHECK(reload(&q, &p));
    pet_update(&q, t + 10 * HOUR);
    CHECK(q.asleep);

    /* off for a few minutes: skipped too, and nothing to say about it */
    CHECK(reload(&q, &p));
    pet_update(&q, t + 600);
    CHECK(q.fullness > fullness - 0.2f && pet_age_days(&q, t + 600) == age && pet_next_event(&q) == PET_EV_NONE);

    /* the clock corrected while running, forward and back */
    q = p;
    pet_clock_jumped();
    pet_update(&q, t + 30 * 86400);
    CHECK(q.stage == PET_STAGE_BABY && pet_next_event(&q) == PET_EV_NONE);
    pet_update(&q, t);
    CHECK(q.last_update == t && q.fullness > fullness - 1);
}

static void test_holiday(void)
{
    int64_t t = T0;
    pet_t p, q;
    hatch(&p, &t);
    p.floor_poops = 1;
    float fullness = p.fullness;
    pet_diary_clear();
    pet_set_holiday(&p, true, t);
    CHECK(pet_do(&p, PET_ACT_FEED, PET_FOOD_MEAL, t).status == PET_REFUSED);
    CHECK(pet_mood(&p) == PET_MOOD_OK);
    t += 10 * 86400;
    pet_update(&p, t);
    CHECK(reload(&q, &p)); /* still away after a restart */
    t += 10 * 86400;
    CHECK(pet_do(&q, PET_ACT_LOG_POOP, 4, t).status == PET_OK && pet_diary_count() == 1);
    CHECK(q.holiday && q.fullness == fullness);
    pet_set_holiday(&q, false, t);
    pet_update(&q, t + 60);
    CHECK(!q.holiday && q.stage == PET_STAGE_BABY && q.fullness > fullness - 1);
    CHECK(pet_do(&q, PET_ACT_FEED, PET_FOOD_MEAL, t + 60).status == PET_OK);
}

static void test_waits_for_clock(void)
{
    pet_t p;
    pet_init(&p, "Test", 5, 1); /* device booted without a clock */
    pet_update(&p, 600);
    CHECK(p.stage == PET_STAGE_EGG && p.born == 5);
    pet_update(&p, T0); /* clock arrives: life starts now, no 56-year jump */
    CHECK(p.born == T0 && p.stage == PET_STAGE_EGG);
    pet_update(&p, T0 + 200);
    CHECK(p.stage == PET_STAGE_BABY);
    pet_update(&p, 10); /* clock lost again: nothing happens */
    CHECK(p.stage == PET_STAGE_BABY && p.last_update == T0 + 200);
}

static void test_owner_poop_feeds_pet(void)
{
    int64_t t = T0;
    pet_t p;
    hatch(&p, &t);
    p.fullness = 20;
    p.gut = 0;
    CHECK(pet_do2(&p, PET_ACT_LOG_POOP, 4, 11, t).status == PET_INVALID); /* > 1 kg */
    pet_result_t r = pet_do2(&p, PET_ACT_LOG_POOP, 4, 3, t);
    CHECK(r.status == PET_OK);
    CHECK(p.fullness > 20 + 20 && p.gut > 10); /* 300 g is a real meal */
    CHECK(strstr(r.msg, "300 g") != NULL);
    CHECK(pet_diary_get(0)->weight_hg == 3 && pet_diary_get(0)->bristol == 4);
    float junk = p.junk;
    pet_do2(&p, PET_ACT_LOG_POOP, 7, 2, t);
    CHECK(p.junk > junk); /* runny poop is junk food */
    /* no weight given still feeds, and is logged as unknown */
    p.fullness = 20;
    pet_do(&p, PET_ACT_LOG_POOP, 4, t);
    CHECK(p.fullness > 20 && pet_diary_get(0)->weight_hg == 0);
}

static void test_save_roundtrip(void)
{
    int64_t t = T0;
    pet_t p, q;
    unsigned char buf[PET_SAVE_MAX];
    hatch(&p, &t);
    pet_do(&p, PET_ACT_FEED, PET_FOOD_SNACK, t);
    CHECK(reload(&q, &p));
    CHECK(q.junk == p.junk);
    size_t n = pet_save(&p, buf, sizeof buf);
    CHECK(pet_save(&p, buf, n - 1) == 0);
    /* any damaged byte is noticed */
    for (size_t i = 0; i < n; i++) {
        buf[i] ^= 0x10;
        CHECK(!pet_load(&q, buf, n));
        buf[i] ^= 0x10;
    }
    CHECK(!pet_load(&q, buf, n - 1));
    memset(buf, 0xAB, sizeof buf);
    CHECK(!pet_load(&q, buf, n));
    char json[512];
    int len = pet_status_json(&p, t, json, sizeof json);
    CHECK(len > 0 && len < (int)sizeof json && strstr(json, "\"stage\":\"baby\""));
}

/* Saves of other lengths: what both versions know is kept, the rest is 0. */
static void test_save_other_versions(void)
{
    unsigned char buf[64], in[24], out[40];
    memset(in, 7, sizeof in);
    size_t n = pet_pack(1, in, sizeof in, buf, sizeof buf);
    CHECK(pet_unpack(1, buf, n, out, sizeof out) == 24 && out[23] == 7 && out[24] == 0);
    CHECK(pet_unpack(1, buf, n, out, 8) == 8);
    CHECK(pet_unpack(2, buf, n, out, sizeof out) == 0);
}

static void test_loads_version_1(void)
{
    pet_t p;
    pet_diary_clear();
    CHECK(pet_load(&p, SAVE_V1, sizeof SAVE_V1));
    CHECK(strcmp(p.name, "Cacca") == 0 && p.stage == PET_STAGE_BABY && p.golden_poops == 1);
    CHECK(p.fullness > SAVE_V1_FULLNESS - 0.01f && p.fullness < SAVE_V1_FULLNESS + 0.01f);
    CHECK(!p.holiday && !p.perfect_run);
    /* the owner's two poops move to the diary, in order */
    CHECK(p.log_count == 1 && pet_log_get(&p, 0)->golden);
    CHECK(pet_diary_count() == 2 && pet_diary_get(0)->bristol == 6 && pet_diary_get(0)->time == SAVE_V1_TIME);
    CHECK(pet_diary_get(1)->bristol == 3 && pet_diary_get(1)->weight_hg == 2);
    /* loaded again (its diary was saved since): not twice */
    CHECK(pet_load(&p, SAVE_V1, sizeof SAVE_V1) && pet_diary_count() == 2);
}

int main(void)
{
    test_hatch();
    test_neglect_makes_accidents();
    test_golden_poops();
    test_joy_matters();
    test_two_weeks();
    test_dehydration_gives_hard_poop();
    test_potty_needs_something();
    test_sickness_and_medicine();
    test_total_neglect_is_gone();
    test_sleeps_at_night();
    test_night_wake_up();
    test_night_wake_not_saved();
    test_night_tries_vary();
    test_owner_log_and_args();
    test_diary();
    test_hatch_now();
    test_time_off_is_skipped();
    test_holiday();
    test_save_roundtrip();
    test_save_other_versions();
    test_loads_version_1();
    test_waits_for_clock();
    test_owner_poop_feeds_pet();
    if (failures) {
        printf("%d check(s) failed\n", failures);
        return 1;
    }
    printf("all pet tests passed\n");
    return 0;
}
