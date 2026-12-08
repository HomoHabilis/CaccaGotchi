/* Mechanics tests for the pet core. Build and run:
 *   cc -I pet/include pet/test/test_pet.c pet/src/pet.c -o test_pet && ./test_pet
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "pet.h"

#define HOUR 3600
#define T0 1764991800 /* 2025-12-06 03:30 UTC, i.e. 12:30 at UTC+9 */

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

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

static void test_good_diet_gives_golden_poop(void)
{
    int64_t t = T0;
    pet_t p;
    hatch(&p, &t);
    p.hydration = 80;
    p.fiber = 60;
    p.junk = 0;
    pet_do(&p, PET_ACT_FEED, PET_FOOD_MEAL, t);
    pet_do(&p, PET_ACT_FEED, PET_FOOD_VEGGIES, t);
    pet_do(&p, PET_ACT_DRINK, 0, t);
    t += 3 * HOUR;
    pet_update(&p, t);
    CHECK(p.bowel >= 25);
    pet_result_t r = pet_do(&p, PET_ACT_POTTY, 0, t);
    CHECK(r.status == PET_OK);
    CHECK(r.bristol == 4 && r.golden);
    CHECK(p.golden_poops == 1 && p.bowel == 0);
    CHECK(pet_log_get(&p, 0)->bristol == 4);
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
    CHECK(sizeof(pet_t) == p.size);
    CHECK(pet_load(&q, &p, sizeof p)); /* like a reboot */
    pet_update(&q, t + 120);
    CHECK(q.asleep);
}

static void test_owner_log_and_args(void)
{
    int64_t t = T0;
    pet_t p;
    hatch(&p, &t);
    CHECK(pet_do(&p, PET_ACT_LOG_POOP, 0, t).status == PET_INVALID);
    CHECK(pet_do(&p, PET_ACT_LOG_POOP, 8, t).status == PET_INVALID);
    CHECK(pet_do(&p, PET_ACT_LOG_POOP, 4, t).status == PET_OK);
    CHECK(p.owner_logs == 1);
    CHECK(pet_log_get(&p, 0)->where == PET_POOP_OWNER);
    for (int a = 0; a < PET_ACT_COUNT; a++) CHECK(pet_action_info((pet_action_t)a)->name != NULL);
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
    CHECK(pet_log_get(&p, 0)->weight_hg == 3 && pet_log_get(&p, 0)->where == PET_POOP_OWNER);
    float junk = p.junk;
    pet_do2(&p, PET_ACT_LOG_POOP, 7, 2, t);
    CHECK(p.junk > junk); /* runny poop is junk food */
    /* no weight given still feeds, and is logged as unknown */
    p.fullness = 20;
    pet_do(&p, PET_ACT_LOG_POOP, 4, t);
    CHECK(p.fullness > 20 && pet_log_get(&p, 0)->weight_hg == 0);
    /* the struct did not grow: old saves still load */
    CHECK(sizeof(pet_poop_t) == 16);
}

static void test_save_roundtrip(void)
{
    int64_t t = T0;
    pet_t p, q;
    hatch(&p, &t);
    pet_do(&p, PET_ACT_FEED, PET_FOOD_SNACK, t);
    CHECK(pet_load(&q, &p, sizeof p));
    CHECK(q.junk == p.junk);
    uint8_t junk[sizeof p];
    memset(junk, 0xAB, sizeof junk);
    CHECK(!pet_load(&q, junk, sizeof junk));
    char buf[512];
    int n = pet_status_json(&p, t, buf, sizeof buf);
    CHECK(n > 0 && n < (int)sizeof buf && strstr(buf, "\"stage\":\"baby\""));
}

int main(void)
{
    test_hatch();
    test_neglect_makes_accidents();
    test_good_diet_gives_golden_poop();
    test_dehydration_gives_hard_poop();
    test_potty_needs_something();
    test_sickness_and_medicine();
    test_total_neglect_is_gone();
    test_sleeps_at_night();
    test_night_wake_up();
    test_night_wake_not_saved();
    test_night_tries_vary();
    test_owner_log_and_args();
    test_save_roundtrip();
    test_waits_for_clock();
    test_owner_poop_feeds_pet();
    if (failures) {
        printf("%d check(s) failed\n", failures);
        return 1;
    }
    printf("all pet tests passed\n");
    return 0;
}
