/*
 * Ball tuning that can be changed while running (kobitokey_ball.c).
 * Side 0 is the right ball, 1 the left.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/sys/util.h>

#define KOBITOKEY_BALL_SIDES 2

#define KOBITOKEY_BALL_INVERT_X BIT(0)
#define KOBITOKEY_BALL_INVERT_Y BIT(1)
#define KOBITOKEY_BALL_NO_X BIT(2)
#define KOBITOKEY_BALL_STRAIGHT BIT(3)

/* The numbers for a whole ball. */
struct kobitokey_ball {
    uint16_t cpi;
    uint16_t slow_speed; /* counts per second */
    uint16_t fast_speed;
    uint16_t slow_gain; /* per-mille */
    uint16_t fast_gain;
    uint8_t accel;      /* 0 or 1 */
    uint8_t exponent;   /* 1..6 */
    uint8_t scroll_x;   /* sideways scroll moves 1/scroll_x */
    uint8_t scroll_y;
    uint8_t flags;      /* KOBITOKEY_BALL_* */
    uint8_t tick;       /* keys mode: movement per key, after 1/15 */
};

/* What a ball does on one layer. */
enum {
    KOBITOKEY_BALL_INHERIT = 0, /* whatever the layer below gives */
    KOBITOKEY_BALL_CURSOR = 1,
    KOBITOKEY_BALL_SCROLL = 2,
    KOBITOKEY_BALL_KEYS = 3,
    KOBITOKEY_BALL_OFF = 4,
};

/* Which of a layer's own numbers stand in for the whole-ball ones. */
#define KOBITOKEY_BALL_OV_CPI BIT(0)
#define KOBITOKEY_BALL_OV_ACCEL BIT(1)
#define KOBITOKEY_BALL_OV_STRAIGHT BIT(2)
#define KOBITOKEY_BALL_OV_SCROLL_Y BIT(3)
#define KOBITOKEY_BALL_OV_SCROLL_X BIT(4)
#define KOBITOKEY_BALL_OV_TICK BIT(5)

/* A key for the ball to press: by behavior local id, as the page sends it. */
struct kobitokey_ball_key {
    uint16_t local_id;
    uint32_t param1;
    uint32_t param2;
};

struct kobitokey_ball_layer_side {
    uint8_t mode; /* KOBITOKEY_BALL_INHERIT .. OFF */
    uint8_t ov;   /* KOBITOKEY_BALL_OV_* */
    uint16_t cpi;
    uint8_t accel;
    uint8_t straight;
    uint8_t scroll_x;
    uint8_t scroll_y;
    uint8_t tick;
    struct kobitokey_ball_key keys[4]; /* left, right, down, up */
};

struct kobitokey_ball_layer {
    struct kobitokey_ball_layer_side side[KOBITOKEY_BALL_SIDES];
    uint8_t led;       /* LED color while this layer is on top (kept for the LED) */
    uint8_t haptic_off; /* no buzz from the right ball on this layer */
};

/* Not tied to a layer. */
struct kobitokey_ball_global {
    int8_t auto_layer; /* layer the ball turns on when it moves; -1 none */
    uint16_t auto_ms;
    uint8_t haptic_scroll; /* buzz from the right ball while scrolling / pressing keys */
};

const struct kobitokey_ball *kobitokey_ball_get(int side);
/* Checked, put in range, and in use straight away; kept only by save. */
int kobitokey_ball_set(int side, const struct kobitokey_ball *b);

int kobitokey_ball_layers(void);
const struct kobitokey_ball_layer *kobitokey_ball_layer_get(int layer);
/* The keys come back with local ids filled in. */
void kobitokey_ball_layer_side_read(int layer, int side, struct kobitokey_ball_layer_side *out);
int kobitokey_ball_layer_side_set(int layer, int side, const struct kobitokey_ball_layer_side *s);
int kobitokey_ball_layer_misc_set(int layer, uint8_t led, uint8_t haptic_off);
const struct kobitokey_ball_global *kobitokey_ball_global_get(void);
int kobitokey_ball_global_set(const struct kobitokey_ball_global *g);

/* Angle as the page shows it (degrees, both sides positive for the usual
 * mounting). The sensor driver keeps its own fixed angle; the difference is
 * turned in kc_ball's rotate role. */
int8_t kobitokey_ball_rotation_get(int side);
int kobitokey_ball_rotation_set(int side, int8_t deg);

bool kobitokey_ball_unsaved(void);
int kobitokey_ball_save(void);
int kobitokey_ball_discard(void);
int kobitokey_ball_reset(void);
