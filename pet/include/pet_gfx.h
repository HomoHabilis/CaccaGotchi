/*
 * Tiny 1-bit raster used to draw the pet scene. No LVGL, no heap.
 * Pixels are 0 = white (paper), 1 = black (ink). The UI wraps a canvas in
 * an LVGL I1 image.
 */
#ifndef CACCAGOTCHI_PET_GFX_H
#define CACCAGOTCHI_PET_GFX_H

#include <stdbool.h>
#include <stdint.h>

#include "pet.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int w, h, stride; /* stride in bytes, MSB = leftmost pixel */
    uint8_t *bits;
} gfx_t;

enum { GFX_WHITE = 0, GFX_BLACK = 1 };

void gfx_clear(gfx_t *g, int c);
void gfx_px(gfx_t *g, int x, int y, int c);
int gfx_get(const gfx_t *g, int x, int y);
void gfx_hline(gfx_t *g, int x0, int x1, int y, int c);
void gfx_vline(gfx_t *g, int x, int y0, int y1, int c);
void gfx_line(gfx_t *g, int x0, int y0, int x1, int y1, int c);
void gfx_rect(gfx_t *g, int x, int y, int w, int h, int c);
void gfx_frame(gfx_t *g, int x, int y, int w, int h, int t, int c);
void gfx_ellipse_fill(gfx_t *g, int cx, int cy, int rx, int ry, int c);
/* white ellipse with a black outline of thickness t */
void gfx_blob(gfx_t *g, int cx, int cy, int rx, int ry, int t);
void gfx_dither(gfx_t *g, int x, int y, int w, int h); /* 50% checker of black */
/* ASCII sprite: '#' black, '.' white, anything else transparent. */
void gfx_sprite(gfx_t *g, const char *const *rows, int x, int y, int scale, bool mirror);
int gfx_sprite_w(const char *const *rows);
int gfx_sprite_h(const char *const *rows);

/* ---- the pet and its room ---- */
typedef enum {
    FACE_AUTO = -1, /* from pet_mood() */
    FACE_HAPPY, FACE_OK, FACE_SAD, FACE_HUNGRY, FACE_THIRSTY, FACE_URGENT, FACE_SICK, FACE_SLEEP,
    FACE_EAT_OPEN, FACE_EAT_CLOSED, FACE_STRAIN, FACE_BLEH, FACE_PROUD, FACE_SURPRISED,
    /* what the AI's voice says it feels (pet_ui_set_emotion) */
    FACE_LAUGH, FACE_CRY, FACE_ANGRY, FACE_LOVE, FACE_THINK, FACE_WINK, FACE_COOL, FACE_SLEEPY,
} gfx_face_t;

typedef struct {
    int frame;       /* animation counter, drives bob/flies */
    gfx_face_t face;
    int look;        /* -1 left, 0 ahead, 1 right */
    int pet_x;       /* centre, 0 = default (100) */
    bool on_toilet;
    bool hide_pet;
    bool night;
    int held_item;   /* gfx_item_t shown next to the mouth, 0 = none */
    int broom_x;     /* >0: draw a broom sweeping at x */
    bool sparkle;
    bool talk;       /* the mouth is open, mid-word */
    bool away;       /* on holiday: no pet, no poops */
    bool crown;      /* golden poop champion */
} gfx_scene_t;

typedef enum {
    ITEM_NONE, ITEM_MEAL, ITEM_VEGGIES, ITEM_SNACK, ITEM_WATER, ITEM_PILL, ITEM_POOP,
} gfx_item_t;

#define GFX_SCENE_W 200
#define GFX_SCENE_H 132
#define GFX_FLOOR_Y 116

void gfx_draw_scene(gfx_t *g, const pet_t *p, const gfx_scene_t *s);
/* returns the y of the top of the head */
int gfx_draw_pet(gfx_t *g, int cx, int base_y, int squash, gfx_face_t face, bool talk, int look, int stage);
/* A wrapped parcel, its middle at cx and its bottom at base_y. lean: -1, 0 or 1;
 * lid: how far the lid has flown up (0 = closed). */
void gfx_draw_parcel(gfx_t *g, int cx, int base_y, int lean, int lid);
void gfx_draw_sparkles(gfx_t *g);
void gfx_draw_egg(gfx_t *g, int cx, int base_y, int wobble);
/* gfx_item_t at 2x, bottom-left corner at (x, y) */
void gfx_draw_item(gfx_t *g, int item, int x, int y);

/* 16x16 menu icons, in menu order */
enum { ICON_FEED, ICON_DRINK, ICON_POTTY, ICON_CLEAN, ICON_PLAY, ICON_MEDICINE, ICON_STATS, ICON_LOG, ICON_COUNT };
extern const char *const *const gfx_icons[ICON_COUNT];
/* Bristol type drawings, index 1..7 (0 unused), 32x6 */
extern const char *const *const gfx_bristol[8];
extern const char *const gfx_poop_small[];

#ifdef __cplusplus
}
#endif
#endif
