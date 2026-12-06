# Pet

The CaccaGotchi pet: game rules and screens, written once and shared by the
firmware and the browser simulator. Nothing here depends on ESP-IDF.

| File | What it is | Depends on |
|---|---|---|
| `include/pet.h`, `src/pet.c` | State, mechanics, actions, save format | C99 only |
| `include/pet_gfx.h`, `src/pet_gfx.c` | 1-bit pixel art: the pet, the room, icons, Bristol drawings | `pet.h` |
| `include/pet_ui.h`, `src/pet_ui.c` | 200x200 screens and two-button navigation | LVGL 9.5 (unscii 8/16 fonts) |
| `test/test_pet.c` | Mechanics tests | `pet.c` |

## How the pet works

Stats run from 0 to 100 and change with real time (pass `now` in unix seconds;
long gaps such as deep sleep are caught up in 1-minute steps).

- Food fills the tummy. It digests into the bowel at about 14 points an hour.
  At 60 the pet needs the potty; at 100 it has an accident on the floor.
- The Bristol type of each poop comes from the diet: water and fiber move it
  toward 4 (a "golden poop"), dehydration and no fiber make it hard (1-2),
  junk food and sickness make it soft (5-7).
- Poops left on the floor, hunger and thirst cost health. Below 35 the pet
  gets sick (medicine cures it). At 0 it goes down the drain and a new egg
  can start.
- It sleeps at night (22:00 to 07:00, babies 20:00 to 08:00) and grows from
  baby to kid after a day and to adult after three.
- Five golden poops earn a crown.
- Logging your own poop (type + weight in 100 g steps) feeds it to the
  CaccaGotchi: about 7 food points per 100 g. Types 3-4 are the good stuff
  (fiber, joy), 1-2 are crunchy and dry it out, 6-7 count as junk food.

## Actions and MCP tools

Every action is in the `pet_action_info()` table with a name, a description
and an optional integer argument, so each maps one-to-one to a XiaoZhi
device-side MCP tool:

| Tool | Argument |
|---|---|
| `self.pet.feed` | `food`: 0 meal, 1 veggies, 2 snack |
| `self.pet.drink` | |
| `self.pet.potty` | |
| `self.pet.flush` | |
| `self.pet.play` | `won`: rounds won out of 5 |
| `self.pet.medicine` | |
| `self.pet.log_poop` | `bristol`: the owner's own poop, 1 to 7; `weight_hg` (optional): weight in 100 g steps, 1 to 10 |
| `self.pet.get_status` | returns `pet_status_json()` |

`pet_ui_do()` runs an action with its animation, the same as choosing it from
the menu.

## Using it on a device

The host provides a `pet_platform_t` (wall-clock time, time zone, load/save,
beeps, random numbers), calls `pet_ui_create()` on a 200x200 LVGL screen,
calls `pet_ui_tick()` every 50 to 200 ms and forwards the BOOT/PWR button
clicks and long presses with `pet_ui_button()`. Wiring this into the XiaoZhi
board code (and the MCP tools) is the next step.
