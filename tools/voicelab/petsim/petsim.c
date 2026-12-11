/* The real pet (pet/src/pet.c) as a small library, so the voice lab's LLM calls the
 * same self.pet.* tools as the firmware and gets the pet's own replies. */
#include <stdlib.h>
#include <string.h>
#include "pet.h"

pet_t *sim_new(const char *name, long long now, unsigned seed, int lang) {
    pet_lang = (pet_lang_t)lang;
    pet_t *p = calloc(1, sizeof *p);
    pet_init(p, name, now, seed);
    return p;
}
void sim_update(pet_t *p, long long now) { pet_update(p, now); }
int sim_do(pet_t *p, int a, int arg, int arg2, long long now, char *msg, int len, int *bristol) {
    pet_result_t r = pet_do2(p, (pet_action_t)a, arg, arg2, now);
    strncpy(msg, r.msg ? r.msg : "", len - 1); msg[len - 1] = 0;
    *bristol = r.bristol;
    return (int)r.status;
}
int sim_status(pet_t *p, long long now, char *buf, int len) { return pet_status_json(p, now, buf, len); }
int sim_count(void) { return PET_ACT_COUNT; }
const pet_action_info_t *sim_info(int a) { return pet_action_info((pet_action_t)a); }
