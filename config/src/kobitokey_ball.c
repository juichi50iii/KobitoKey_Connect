/*
 * KobitoKey ball tuning that the settings page can change.
 *
 * Both balls are worked out here on the right half (the left ball's
 * movement arrives over the split as it comes off the sensor), so one
 * processor holds everything about both and the page can change it while
 * the keyboard runs:
 *
 *   whole ball  speed (cpi, reached by scaling the sensor's own cpi), the
 *               speed-dependent acceleration (the same curve as
 *               zmk,input-processor-accel, whose comments explain it),
 *               scroll 1/x 1/y, direction, sideways on/off, straight-lock
 *   per layer   what the ball does (cursor, scroll, keys, off, or the same as
 *               the layer below), the numbers that layer uses instead of the
 *               whole-ball ones, and the four keys it presses in keys mode
 *   global      the layer the ball turns on when it moves (kc_auto_layer
 *               reads it), and whether scrolling buzzes
 *
 * Cells: <side role>. side 0 right / 1 left. role 3 routes by layer and is
 * what the listeners use; 0 cursor / 1 scroll / 2 fine scroll are the fixed
 * roles of the first version, kept so an older overlay still builds.
 *
 * Layers are resolved the way ZMK's listener overrides were: the highest
 * active layer that gives the ball a role decides it. A layer's own numbers
 * win over the role-giving layer's, which win over the whole-ball ones.
 *
 * The devicetree node gives the starting values (children for layers).
 * Changes from the page are used at once and kept only when the page saves.
 * Like the keymap, the firmware wins: the saved values carry a fingerprint
 * of the starting values, and a firmware built with different ones drops
 * them at boot.
 */

#define DT_DRV_COMPAT kobitokey_input_processor_ball

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/util.h>

#include <drivers/behavior.h>
#include <drivers/input_processor.h>
#include <zmk/behavior.h>
#include <zmk/keymap.h>
#include <zmk/virtual_key_position.h>
#include <kobitokey_ball.h>
#include <kobitokey_layers.h>
#if IS_ENABLED(CONFIG_RGBLED_WIDGET_SHOW_LAYER_COLORS) && \
    (!IS_ENABLED(CONFIG_ZMK_SPLIT) || IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL))
#include <zmk_rgbled_widget/widget.h>
#define REFRESH_LAYER_COLOR() rgbled_widget_refresh_layer_color()
#else
#define REFRESH_LAYER_COLOR()
#endif

#if IS_ENABLED(CONFIG_KOBITOKEY_HAPTIC)
#include "kobitokey_haptic.h"
#endif

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(kobitokey_ball, CONFIG_ZMK_LOG_LEVEL);

#define ACCEL_MIN_INTERVAL_MS 10
#define LAYERS ZMK_KEYMAP_LAYERS_LEN

/* keys mode, as zip_keybind_keys was set: 1/15 first, then a key per tick */
#define KEYS_DIV 15
#define KEYS_TAP_MS 10
#define KEYS_MAX_PENDING 5
#define KEYS_MAX_STEP 200

enum { ROLE_CURSOR = 0, ROLE_SCROLL = 1, ROLE_FINE = 2, ROLE_ROUTE = 3, ROLE_ROTATE = 4 };

/* ---------- starting values from the devicetree ---------- */

#define BP(prop, i) DT_INST_PROP_BY_IDX(0, prop, i)
#define FLAGS(i)                                                                                   \
    ((BP(scroll_invert_x, i) ? KOBITOKEY_BALL_INVERT_X : 0) |                                       \
     (BP(scroll_invert_y, i) ? KOBITOKEY_BALL_INVERT_Y : 0) |                                       \
     (BP(scroll_no_x, i) ? KOBITOKEY_BALL_NO_X : 0) |                                               \
     (BP(straight_lock, i) ? KOBITOKEY_BALL_STRAIGHT : 0))
#define DEFAULTS(i)                                                                                \
    {                                                                                              \
        .cpi = BP(cpi, i), .slow_speed = BP(slow_speed, i), .fast_speed = BP(fast_speed, i),          \
        .slow_gain = BP(slow_gain, i), .fast_gain = BP(fast_gain, i), .accel = BP(accel, i),          \
        .exponent = BP(curve_exponent, i), .scroll_x = BP(scroll_x, i),                              \
        .scroll_y = BP(scroll_y, i), .flags = FLAGS(i), .tick = BP(tick, i),                         \
    }

static const struct kobitokey_ball defaults[KOBITOKEY_BALL_SIDES] = {DEFAULTS(0), DEFAULTS(1)};
static const uint16_t hw_cpi[KOBITOKEY_BALL_SIDES] = {BP(hw_cpi, 0), BP(hw_cpi, 1)};

/* Layer starting values are filled in at init from the children. Keys from
 * the devicetree are known by behavior name; local ids are only settled once
 * settings have loaded, so they are looked up when needed. */
static struct kobitokey_ball_layer def_layers[LAYERS];
/* LAYERS expands through DT_FOREACH_CHILD, which cannot be used again inside
 * the DT_FOREACH_CHILD that walks this node's children. */
static const int layers_count = LAYERS;
static const char *def_names[LAYERS][KOBITOKEY_BALL_SIDES][4];
static struct kobitokey_ball_global def_global;

static struct kobitokey_ball live[KOBITOKEY_BALL_SIDES], saved[KOBITOKEY_BALL_SIDES];
static struct kobitokey_ball_layer live_layers[LAYERS], saved_layers[LAYERS];
static const char *live_names[LAYERS][KOBITOKEY_BALL_SIDES][4];
static const char *saved_names[LAYERS][KOBITOKEY_BALL_SIDES][4];
static struct kobitokey_ball_global live_global, saved_global;

static const struct device *const axis_lock = DEVICE_DT_GET(DT_INST_PHANDLE(0, axis_lock));

/* ----- the angle ----- */

#define ROT_MAX 90
#if DT_INST_NODE_HAS_PROP(0, rotation)
static const int8_t def_rot[KOBITOKEY_BALL_SIDES] = {(int8_t)(int32_t)BP(rotation, 0),
                                                     (int8_t)(int32_t)BP(rotation, 1)};
static const int16_t hw_rot[KOBITOKEY_BALL_SIDES] = {(int16_t)(int32_t)BP(hw_rotation, 0),
                                                     (int16_t)(int32_t)BP(hw_rotation, 1)};
#define ROT_DEVICES 1
/* The input devices come from chosen nodes, not a property of this node: a
 * phandle here would make this processor wait for the sensor driver at boot
 * (it starts last, at 99), and nothing needs that. */
static const struct device *const rot_dev[KOBITOKEY_BALL_SIDES] = {
    DEVICE_DT_GET(DT_CHOSEN(kobitokey_ball_right)), DEVICE_DT_GET(DT_CHOSEN(kobitokey_ball_left))};
#else
static const int8_t def_rot[KOBITOKEY_BALL_SIDES];
static const int16_t hw_rot[KOBITOKEY_BALL_SIDES];
#define ROT_DEVICES 0
#endif
static int8_t live_rot[KOBITOKEY_BALL_SIDES], saved_rot[KOBITOKEY_BALL_SIDES];

int8_t kobitokey_ball_rotation_get(int side) {
    return side >= 0 && side < KOBITOKEY_BALL_SIDES ? live_rot[side] : 0;
}

int kobitokey_ball_rotation_set(int side, int8_t deg) {
    if (side < 0 || side >= KOBITOKEY_BALL_SIDES) {
        return -EINVAL;
    }
    live_rot[side] = CLAMP(deg, -ROT_MAX, ROT_MAX);
    return 0;
}

/* What is left to turn after the driver, in the driver's own sense. */
static int16_t rot_delta(int side) {
    const int16_t want = side == 1 ? -live_rot[side] : live_rot[side];
    return want - hw_rot[side];
}

/* ---------- the numbers ---------- */

static void tidy(struct kobitokey_ball *b) {
    b->cpi = CLAMP(b->cpi, 100, 4000);
    b->slow_speed = CLAMP(b->slow_speed, 0, 20000);
    b->fast_speed = CLAMP(b->fast_speed, b->slow_speed + 1, 20001);
    b->slow_gain = CLAMP(b->slow_gain, 100, 10000);
    b->fast_gain = CLAMP(b->fast_gain, b->slow_gain, 10000);
    b->accel = b->accel ? 1 : 0;
    b->exponent = CLAMP(b->exponent, 1, 6);
    b->scroll_x = MAX(b->scroll_x, 1);
    b->scroll_y = MAX(b->scroll_y, 1);
    b->tick = MAX(b->tick, 1);
    b->flags &= KOBITOKEY_BALL_INVERT_X | KOBITOKEY_BALL_INVERT_Y | KOBITOKEY_BALL_NO_X |
                KOBITOKEY_BALL_STRAIGHT;
}

static void tidy_side(struct kobitokey_ball_layer_side *s) {
    if (s->mode > KOBITOKEY_BALL_OFF) {
        s->mode = KOBITOKEY_BALL_INHERIT;
    }
    s->ov &= KOBITOKEY_BALL_OV_CPI | KOBITOKEY_BALL_OV_ACCEL | KOBITOKEY_BALL_OV_STRAIGHT |
             KOBITOKEY_BALL_OV_SCROLL_Y | KOBITOKEY_BALL_OV_SCROLL_X | KOBITOKEY_BALL_OV_TICK;
    s->cpi = CLAMP(s->cpi, 100, 4000);
    s->accel = s->accel ? 1 : 0;
    s->straight = s->straight ? 1 : 0;
    s->scroll_x = MAX(s->scroll_x, 1);
    s->scroll_y = MAX(s->scroll_y, 1);
    s->tick = MAX(s->tick, 1);
}

const struct kobitokey_ball *kobitokey_ball_get(int side) {
    return side >= 0 && side < KOBITOKEY_BALL_SIDES ? &live[side] : NULL;
}

int kobitokey_ball_set(int side, const struct kobitokey_ball *b) {
    if (side < 0 || side >= KOBITOKEY_BALL_SIDES) {
        return -EINVAL;
    }
    struct kobitokey_ball t = *b;
    tidy(&t);
    live[side] = t;
    return 0;
}

int kobitokey_ball_layers(void) { return LAYERS; }

const struct kobitokey_ball_layer *kobitokey_ball_layer_get(int layer) {
    return layer >= 0 && layer < LAYERS ? &live_layers[layer] : NULL;
}

static uint16_t key_id(int layer, int side, int k) {
    const char *name = live_names[layer][side][k];
    return name ? zmk_behavior_get_local_id(name) : live_layers[layer].side[side].keys[k].local_id;
}

void kobitokey_ball_layer_side_read(int layer, int side, struct kobitokey_ball_layer_side *out) {
    *out = live_layers[layer].side[side];
    for (int k = 0; k < 4; k++) {
        out->keys[k].local_id = key_id(layer, side, k);
    }
}

int kobitokey_ball_layer_side_set(int layer, int side, const struct kobitokey_ball_layer_side *s) {
    if (layer < 0 || layer >= LAYERS || side < 0 || side >= KOBITOKEY_BALL_SIDES) {
        return -EINVAL;
    }
    struct kobitokey_ball_layer_side t = *s;
    tidy_side(&t);
    live_layers[layer].side[side] = t;
    for (int k = 0; k < 4; k++) {
        live_names[layer][side][k] = NULL;
    }
    return 0;
}

int kobitokey_ball_layer_misc_set(int layer, uint8_t led, uint8_t haptic_off) {
    if (layer < 0 || layer >= LAYERS) {
        return -EINVAL;
    }
    live_layers[layer].led = led & 0x7;
    live_layers[layer].haptic_off = haptic_off ? 1 : 0;
    REFRESH_LAYER_COLOR();
    return 0;
}

const struct kobitokey_ball_global *kobitokey_ball_global_get(void) { return &live_global; }

int kobitokey_ball_global_set(const struct kobitokey_ball_global *g) {
    struct kobitokey_ball_global t = *g;
    if (t.auto_layer >= LAYERS || t.auto_layer < -1) {
        t.auto_layer = -1;
    }
    t.auto_ms = CLAMP(t.auto_ms, 100, 60000);
    t.haptic_scroll = t.haptic_scroll ? 1 : 0;
    live_global = t;
    return 0;
}

bool kobitokey_ball_unsaved(void) {
    return memcmp(live, saved, sizeof(live)) || memcmp(live_layers, saved_layers, sizeof(live_layers)) ||
           memcmp(live_names, saved_names, sizeof(live_names)) ||
           memcmp(&live_global, &saved_global, sizeof(live_global)) ||
           memcmp(live_rot, saved_rot, sizeof(live_rot));
}

/* ---------- fingerprint of the starting values ---------- */

static uint32_t fnv(uint32_t h, const void *data, size_t len) {
    const uint8_t *p = data;
    while (len--) {
        h = (h ^ *p++) * 16777619u;
    }
    return h;
}

/* Only the layers the firmware starts with: the spare (reserved) ones for the
 * page's "add a layer" can grow without dropping what was saved. */
static const int stock_layers = MIN(KOBITOKEY_STOCK_LAYERS, LAYERS);

static uint32_t defaults_fp(void) {
    uint32_t h = fnv(2166136261u, defaults, sizeof(defaults));
    h = fnv(h, def_layers, sizeof(def_layers[0]) * stock_layers);
    h = fnv(h, &def_global, sizeof(def_global));
    for (int l = 0; l < stock_layers; l++) {
        for (int s = 0; s < KOBITOKEY_BALL_SIDES; s++) {
            for (int k = 0; k < 4; k++) {
                const char *n = def_names[l][s][k];
                if (n) {
                    h = fnv(h, n, strlen(n));
                }
            }
        }
    }
    return h;
}

/* ---------- kept in settings ---------- */

/* Saved with local ids in place of names. */
static void layer_for_saving(int l, struct kobitokey_ball_layer *out) {
    *out = live_layers[l];
    for (int s = 0; s < KOBITOKEY_BALL_SIDES; s++) {
        for (int k = 0; k < 4; k++) {
            out->side[s].keys[k].local_id = key_id(l, s, k);
        }
    }
}

int kobitokey_ball_save(void) {
    uint32_t fp = defaults_fp();
    int ret = settings_save_one("kcball/v", live, sizeof(live));
    for (int l = 0; ret == 0 && l < LAYERS; l++) {
        if (!memcmp(&live_layers[l], &saved_layers[l], sizeof(live_layers[l])) &&
            !memcmp(live_names[l], saved_names[l], sizeof(live_names[l]))) {
            continue;
        }
        struct kobitokey_ball_layer t;
        layer_for_saving(l, &t);
        char key[16];
        snprintf(key, sizeof(key), "kcball/l%d", l);
        ret = settings_save_one(key, &t, sizeof(t));
        if (ret == 0) {
            /* from now on this layer is known by local id */
            live_layers[l] = t;
            memset(live_names[l], 0, sizeof(live_names[l]));
        }
    }
    if (ret == 0) {
        ret = settings_save_one("kcball/g", &live_global, sizeof(live_global));
    }
    if (ret == 0) {
        /* Kept apart, with the starting angles it was set against, so the
         * other saved values do not depend on it. */
        const int8_t r[4] = {def_rot[0], def_rot[1], live_rot[0], live_rot[1]};
        ret = settings_save_one("kcball/r", r, sizeof(r));
    }
    if (ret == 0) {
        ret = settings_save_one("kcball/fp", &fp, sizeof(fp));
    }
    if (ret == 0) {
        memcpy(saved, live, sizeof(saved));
        memcpy(saved_layers, live_layers, sizeof(saved_layers));
        memcpy(saved_names, live_names, sizeof(saved_names));
        saved_global = live_global;
        memcpy(saved_rot, live_rot, sizeof(saved_rot));
    }
    return ret;
}

int kobitokey_ball_discard(void) {
    memcpy(live, saved, sizeof(live));
    memcpy(live_layers, saved_layers, sizeof(live_layers));
    memcpy(live_names, saved_names, sizeof(live_names));
    live_global = saved_global;
    memcpy(live_rot, saved_rot, sizeof(live_rot));
    REFRESH_LAYER_COLOR();
    return 0;
}

static void use_defaults(void) {
    memcpy(live, defaults, sizeof(live));
    memcpy(saved, defaults, sizeof(saved));
    memcpy(live_layers, def_layers, sizeof(live_layers));
    memcpy(saved_layers, def_layers, sizeof(saved_layers));
    memcpy(live_names, def_names, sizeof(live_names));
    memcpy(saved_names, def_names, sizeof(saved_names));
    live_global = saved_global = def_global;
    memcpy(live_rot, def_rot, sizeof(live_rot));
    memcpy(saved_rot, def_rot, sizeof(saved_rot));
}

int kobitokey_ball_reset(void) {
    use_defaults();
    REFRESH_LAYER_COLOR();
    char key[16];
    for (int l = 0; l < LAYERS; l++) {
        snprintf(key, sizeof(key), "kcball/l%d", l);
        settings_delete(key);
    }
    settings_delete("kcball/g");
    settings_delete("kcball/r");
    settings_delete("kcball/fp");
    return settings_delete("kcball/v");
}

static struct kobitokey_ball loaded[KOBITOKEY_BALL_SIDES];
static bool loaded_found;
static struct kobitokey_ball_layer loaded_layers[LAYERS];
static bool loaded_layer_found[LAYERS];
static struct kobitokey_ball_global loaded_global;
static bool loaded_global_found;
static uint32_t loaded_fp;
static bool loaded_fp_found;
static int8_t loaded_rot[4];
static bool loaded_rot_found;

static int ball_settings_set(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg) {
    const char *next;
    if (settings_name_steq(name, "v", NULL) && len == sizeof(loaded)) {
        loaded_found = read_cb(cb_arg, loaded, sizeof(loaded)) == sizeof(loaded);
    } else if (settings_name_steq(name, "g", NULL) && len == sizeof(loaded_global)) {
        loaded_global_found =
            read_cb(cb_arg, &loaded_global, sizeof(loaded_global)) == sizeof(loaded_global);
    } else if (settings_name_steq(name, "r", NULL) && len == sizeof(loaded_rot)) {
        loaded_rot_found = read_cb(cb_arg, loaded_rot, sizeof(loaded_rot)) == sizeof(loaded_rot);
    } else if (settings_name_steq(name, "fp", NULL) && len == sizeof(loaded_fp)) {
        loaded_fp_found = read_cb(cb_arg, &loaded_fp, sizeof(loaded_fp)) == sizeof(loaded_fp);
    } else if (name[0] == 'l' && settings_name_next(name, &next) > 0 && !next) {
        /* settings_name_next gives the length of this part of the name; next is
         * NULL when nothing follows it */
        int l = atoi(name + 1);
        if (l >= 0 && l < LAYERS && len == sizeof(loaded_layers[l])) {
            loaded_layer_found[l] =
                read_cb(cb_arg, &loaded_layers[l], sizeof(loaded_layers[l])) ==
                sizeof(loaded_layers[l]);
        }
    }
    return 0;
}

static int ball_settings_commit(void) {
    /* The angle: kept only while the firmware's starting angles are the same. */
    if (loaded_rot_found && loaded_rot[0] == def_rot[0] && loaded_rot[1] == def_rot[1]) {
        for (int i = 0; i < KOBITOKEY_BALL_SIDES; i++) {
            kobitokey_ball_rotation_set(i, loaded_rot[2 + i]);
        }
        memcpy(saved_rot, live_rot, sizeof(saved_rot));
    }

    bool any = loaded_found || loaded_global_found;
    for (int l = 0; l < LAYERS; l++) {
        any |= loaded_layer_found[l];
    }
    if (!any) {
        return 0;
    }
    if (!loaded_fp_found || loaded_fp != defaults_fp()) {
        LOG_INF("ball defaults in firmware changed: dropping saved ball settings");
        return 0;
    }
    if (loaded_found) {
        for (int i = 0; i < KOBITOKEY_BALL_SIDES; i++) {
            tidy(&loaded[i]);
        }
        memcpy(live, loaded, sizeof(live));
    }
    for (int l = 0; l < LAYERS; l++) {
        if (!loaded_layer_found[l]) {
            continue;
        }
        for (int s = 0; s < KOBITOKEY_BALL_SIDES; s++) {
            tidy_side(&loaded_layers[l].side[s]);
        }
        live_layers[l] = loaded_layers[l];
        memset(live_names[l], 0, sizeof(live_names[l]));
    }
    if (loaded_global_found) {
        kobitokey_ball_global_set(&loaded_global);
    }
    memcpy(saved, live, sizeof(saved));
    memcpy(saved_layers, live_layers, sizeof(saved_layers));
    memcpy(saved_names, live_names, sizeof(saved_names));
    saved_global = live_global;
    REFRESH_LAYER_COLOR();
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(kobitokey_ball, "kcball", NULL, ball_settings_set,
                               ball_settings_commit, NULL);

/* ---------- the processor ---------- */

struct side_state {
    int32_t cpi_rem[2];
    int32_t accel_rem[2];
    int32_t scroll_rem[2];
    int32_t keys_rem[2];
    int64_t last_ms;
    uint32_t speed;
    uint8_t last_mode;
};

static struct side_state st[KOBITOKEY_BALL_SIDES];

static uint32_t gain_for(const struct kobitokey_ball *b, uint32_t speed) {
    if (speed <= b->slow_speed) {
        return b->slow_gain;
    }
    if (speed >= b->fast_speed) {
        return b->fast_gain;
    }
    const uint32_t span = b->fast_speed - b->slow_speed;
    const uint32_t into = speed - b->slow_speed;
    uint64_t shaped = 1000;
    for (uint8_t i = 0; i < b->exponent; i++) {
        shaped = shaped * into / span;
    }
    return b->slow_gain + (uint32_t)((uint64_t)(b->fast_gain - b->slow_gain) * shaped / 1000);
}

static int32_t scale(int32_t v, int32_t mul, int32_t div, int32_t *rem) {
    const int32_t s = v * mul + *rem;
    const int32_t out = s / div;
    *rem = s - out * div;
    return out;
}

/* What decides the ball right now. */
struct resolved {
    uint8_t mode;
    uint8_t from; /* layer that gave the role */
    uint8_t top;  /* highest active layer */
    uint16_t cpi;
    bool accel, straight;
    uint8_t scroll_x, scroll_y, tick;
    bool hap_off; /* このレイヤーでスクロールの振動を切っているか */
};

static void resolve(int side, struct resolved *r) {
    const struct kobitokey_ball *b = &live[side];
    r->top = zmk_keymap_highest_layer_active();
    r->mode = KOBITOKEY_BALL_OFF;
    r->from = 0;
    for (int l = LAYERS - 1; l >= 0; l--) {
        if ((l == 0 || zmk_keymap_layer_active(l)) &&
            live_layers[l].side[side].mode != KOBITOKEY_BALL_INHERIT) {
            r->mode = live_layers[l].side[side].mode;
            r->from = l;
            break;
        }
    }
    const struct kobitokey_ball_layer_side *own = &live_layers[r->top].side[side];
    const struct kobitokey_ball_layer_side *giver = &live_layers[r->from].side[side];
#define PICK(bit, field, whole)                                                                    \
    ((own->ov & (bit)) ? own->field : (giver->ov & (bit)) ? giver->field : (whole))
    r->cpi = PICK(KOBITOKEY_BALL_OV_CPI, cpi, b->cpi);
    r->accel = PICK(KOBITOKEY_BALL_OV_ACCEL, accel, b->accel);
    r->straight = PICK(KOBITOKEY_BALL_OV_STRAIGHT, straight, !!(b->flags & KOBITOKEY_BALL_STRAIGHT));
    r->scroll_x = PICK(KOBITOKEY_BALL_OV_SCROLL_X, scroll_x, b->scroll_x);
    r->scroll_y = PICK(KOBITOKEY_BALL_OV_SCROLL_Y, scroll_y, b->scroll_y);
    r->tick = PICK(KOBITOKEY_BALL_OV_TICK, tick, b->tick);
#undef PICK
    /* ボールが「下と同じ」のレイヤーは、
     * 振動のオフも役割をくれたレイヤーに従う。自分で役割を持つレイヤーは自分の値。 */
    r->hap_off = live_layers[own->mode == KOBITOKEY_BALL_INHERIT ? r->from : r->top].haptic_off;
}

/*
 * The sensors' mounting, per role, as the listeners had it: the right ball
 * inverted X for the cursor, nothing for scrolling, X and Y for keys; the
 * left ball sits the other way round, so each of those flips once more.
 *
 * the mounting differs by model, so it is given as which axes the
 * cursor flips (mount-invert, bit0 X / bit1 Y, <right left>); left out, it is
 * the KobitoKey above (right 1, left 2). Scroll is the cursor with X flipped
 * once more, keys the cursor with Y flipped once more, which is exactly what
 * the fixed table said for both balls.
 */
#if DT_INST_NODE_HAS_PROP(0, mount_invert)
static const uint8_t mount[KOBITOKEY_BALL_SIDES] = {BP(mount_invert, 0), BP(mount_invert, 1)};
#else
static const uint8_t mount[KOBITOKEY_BALL_SIDES] = {1, 2};
#endif

static bool invert(int side, uint8_t mode, int axis) {
    const bool cur = mount[side] & BIT(axis);
    switch (mode) {
    case KOBITOKEY_BALL_CURSOR:
        return cur;
    case KOBITOKEY_BALL_KEYS:
        return axis == 1 ? !cur : cur;
    default:
        return axis == 0 ? !cur : cur;
    }
}

static void buzz(int side, const struct resolved *r, int32_t v) {
#if IS_ENABLED(CONFIG_KOBITOKEY_HAPTIC)
    /* The left ball buzzes its own half (kobitokey_haptic.c on the left). */
    if (side == 0 && v != 0 && live_global.haptic_scroll && !r->hap_off) {
        kobitokey_haptic_pulse_rel(v);
    }
#endif
}

/*
 * 左のボールで「刻み」の振動を鳴らすか。
 * 左のボールの振動は左手が自分で鳴らしている(kobitokey_haptic.c の input
 * callback)。左手はボールの役割を知らないので、カーソルでも鳴っていた。
 * 役割を決めているのはここ(右手)なので、「鳴らしてよいか」をここで決めて、
 * 変わったときに hap_tick 経由で左手へ渡す。左手が入れ直されて忘れても
 * いいように、ボールが動いている間は3秒おきに送り直す。
 */
#if IS_ENABLED(CONFIG_KOBITOKEY_HAPTIC) && IS_ENABLED(CONFIG_ZMK_SPLIT) &&                       \
    IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
#include <zmk/split/central.h>

#define LEFT_BUZZ_RESEND_MS 3000
static atomic_t left_buzz_want = ATOMIC_INIT(1);
static int left_buzz_sent = -1;
static int64_t left_buzz_ms;

static void left_buzz_fn(struct k_work *work) {
    const int want = atomic_get(&left_buzz_want) ? 1 : 0;
    struct zmk_behavior_binding binding = {
        .behavior_dev = "hap_tick",
        .param1 = want,
        .param2 = KOBITOKEY_HAPTIC_BALL_CMD,
    };
    for (int src = 0; src < ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT; src++) {
        struct zmk_behavior_binding_event ev = {
            .position = 0,
            .timestamp = k_uptime_get(),
            .source = src,
        };
        int err = zmk_split_central_invoke_behavior(src, &binding, ev, true);
        if (err) {
            LOG_DBG("left ball buzz flag: %d", err);
            return; /* 次に動いたときにまた送る */
        }
    }
    left_buzz_sent = want;
    left_buzz_ms = k_uptime_get();
}
static K_WORK_DEFINE(left_buzz_work, left_buzz_fn);

static void left_buzz_note(const struct resolved *r) {
    const int want = (r->mode == KOBITOKEY_BALL_SCROLL || r->mode == KOBITOKEY_BALL_KEYS) &&
                     live_global.haptic_scroll && !r->hap_off;
    atomic_set(&left_buzz_want, want);
    if (want != left_buzz_sent || k_uptime_get() - left_buzz_ms > LEFT_BUZZ_RESEND_MS) {
        k_work_submit(&left_buzz_work);
    }
}
#define LEFT_BUZZ_NOTE(side, r)                                                                    \
    do {                                                                                           \
        if ((side) == 1) {                                                                         \
            left_buzz_note(r);                                                                     \
        }                                                                                          \
    } while (0)
#else
#define LEFT_BUZZ_NOTE(side, r)
#endif

static int32_t cursor(int side, int32_t v, int axis, const struct resolved *r) {
    const struct kobitokey_ball *b = &live[side];
    struct side_state *s = &st[side];

    v = scale(v, r->cpi, hw_cpi[side], &s->cpi_rem[axis]);
    if (!r->accel) {
        return v;
    }
    const int64_t now = k_uptime_get();
    const int64_t elapsed = s->last_ms > 0 ? now - s->last_ms : 0;
    s->last_ms = now;
    if (elapsed <= 0 || elapsed >= DT_INST_PROP(0, idle_ms)) {
        s->speed = 0;
        s->accel_rem[0] = s->accel_rem[1] = 0;
    } else {
        const int64_t interval = MAX(elapsed, (int64_t)ACCEL_MIN_INTERVAL_MS);
        const uint32_t instant = (uint32_t)((int64_t)(v < 0 ? -v : v) * 1000 / interval);
        s->speed = (s->speed * 3 + instant) / 4;
    }
    return scale(v, gain_for(b, s->speed), 1000, &s->accel_rem[axis]);
}

static int scroll(int side, struct input_event *event, int axis, const struct resolved *r,
                  int fine, struct zmk_input_processor_state *state, bool map_to_wheel) {
    const struct kobitokey_ball *b = &live[side];
    struct side_state *s = &st[side];

    int32_t v = event->value;
    if (axis == 0 && (b->flags & KOBITOKEY_BALL_INVERT_X)) {
        v = -v;
    }
    if (axis == 1 && (b->flags & KOBITOKEY_BALL_INVERT_Y)) {
        v = -v;
    }

    /* Divisors in tenths, so the old fine-scroll role can be 2.5 times heavier. */
    const int32_t div10 = (axis == 0 ? r->scroll_x : r->scroll_y) * (fine ? 25 : 10);
    v = scale(v, 10, div10, &s->scroll_rem[axis]);
    if (axis == 0 && (b->flags & KOBITOKEY_BALL_NO_X)) {
        v = 0;
    }
    event->value = v;

    int ret = ZMK_INPUT_PROC_CONTINUE;
    if (r->straight && device_is_ready(axis_lock)) {
        ret = zmk_input_processor_handle_event(axis_lock, event, 0, 0, state);
    }
    if (map_to_wheel) {
        buzz(side, r, event->value);
        event->code = axis == 0 ? INPUT_REL_HWHEEL : INPUT_REL_WHEEL;
    }
    return ret;
}

/* ----- keys mode: the ball presses keys, a tap per tick of movement ----- */

struct keys_state {
    int32_t frame[2]; /* this frame's movement, until the Y event ends it */
    int32_t delta[2];
    uint8_t pressed; /* BIT(k) for keys[k] held */
    struct zmk_behavior_binding held[4]; /* released as pressed, even if the layer moved on */
    uint8_t layer, device_index;
    uint8_t tick;
    struct k_work_delayable work;
};

static struct keys_state ks[KOBITOKEY_BALL_SIDES];

static void keys_invoke(int side, int k, bool pressed) {
    struct keys_state *q = &ks[side];
    if (pressed == !!(q->pressed & BIT(k))) {
        return;
    }
    if (pressed) {
        const struct kobitokey_ball_layer_side *ls = &live_layers[q->layer].side[side];
        const char *name = live_names[q->layer][side][k];
        if (!name) {
            name = zmk_behavior_find_behavior_name_from_local_id(ls->keys[k].local_id);
        }
        if (!name) {
            return;
        }
        q->held[k] = (struct zmk_behavior_binding){
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_LOCAL_IDS_IN_BINDINGS)
            .local_id = ls->keys[k].local_id,
#endif
            .behavior_dev = name,
            .param1 = ls->keys[k].param1,
            .param2 = ls->keys[k].param2,
        };
        q->pressed |= BIT(k);
    } else {
        q->pressed &= ~BIT(k);
    }
    struct zmk_behavior_binding_event ev = {
        .position = ZMK_VIRTUAL_KEY_POSITION_BEHAVIOR_INPUT_PROCESSOR(q->device_index, 20 + side),
        .timestamp = k_uptime_get(),
#if IS_ENABLED(CONFIG_ZMK_SPLIT)
        .source = ZMK_POSITION_STATE_CHANGE_SOURCE_LOCAL,
#endif
    };
    zmk_behavior_invoke_binding(&q->held[k], ev, pressed);
}

static void keys_work_fn(struct k_work *work) {
    struct k_work_delayable *d = k_work_delayable_from_work(work);
    struct keys_state *q = CONTAINER_OF(d, struct keys_state, work);
    const int side = q - ks;
    const int32_t tick = q->tick;

    for (int k = 0; k < 4; k++) {
        keys_invoke(side, k, false);
    }
    bool any = false;
    /* keys[] is left, right, down, up; positive X and Y fire right-hand
     * index 0 and 3 in zip_keybind's numbering, which the inversions above
     * were set against. */
    if (abs(q->delta[0]) >= tick) {
        keys_invoke(side, q->delta[0] > 0 ? 0 : 1, true);
        q->delta[0] += q->delta[0] > 0 ? -tick : tick;
        any = true;
    }
    if (abs(q->delta[1]) >= tick) {
        keys_invoke(side, q->delta[1] > 0 ? 3 : 2, true);
        q->delta[1] += q->delta[1] > 0 ? -tick : tick;
        any = true;
    }
    if (any) {
        k_work_schedule(&q->work, K_MSEC(KEYS_TAP_MS));
    }
}

static int keys(int side, struct input_event *event, int axis, const struct resolved *r,
                struct zmk_input_processor_state *state) {
    struct side_state *s = &st[side];
    struct keys_state *q = &ks[side];

    int32_t v = scale(event->value, 1, KEYS_DIV, &s->keys_rem[axis]);
    buzz(side, r, v);
    if (abs(v) <= KEYS_MAX_STEP) {
        q->frame[axis] = v;
    }
    if (!event->sync) {
        return ZMK_INPUT_PROC_STOP;
    }

    /* 4-way: the frame's whole movement goes to its stronger axis. */
    const int32_t ax = abs(q->frame[0]), ay = abs(q->frame[1]);
    const int32_t move = MAX(ax, ay) + ((MIN(ax, ay) * 3) >> 3);
    const int32_t max_delta = KEYS_MAX_PENDING * r->tick;
    if (ax || ay) {
        if (ax > ay) {
            q->delta[0] = CLAMP(q->delta[0] + (q->frame[0] < 0 ? -move : move), -max_delta, max_delta);
        } else {
            q->delta[1] = CLAMP(q->delta[1] + (q->frame[1] < 0 ? -move : move), -max_delta, max_delta);
        }
    }
    q->frame[0] = q->frame[1] = 0;

    if (abs(q->delta[0]) >= r->tick || abs(q->delta[1]) >= r->tick) {
        q->layer = r->from;
        q->tick = r->tick;
        q->device_index = state ? state->input_device_index : 0;
        if (!k_work_delayable_is_pending(&q->work)) {
            k_work_schedule(&q->work, K_NO_WAIT);
        }
    }
    return ZMK_INPUT_PROC_STOP;
}

static int route(int side, struct input_event *event, int axis,
                 struct zmk_input_processor_state *state) {
    struct resolved r;
    resolve(side, &r);
    LEFT_BUZZ_NOTE(side, &r);

    if (r.mode != st[side].last_mode) {
        /* a new role starts from rest */
        memset(&st[side], 0, sizeof(st[side]));
        st[side].last_mode = r.mode;
        ks[side].delta[0] = ks[side].delta[1] = 0;
        ks[side].frame[0] = ks[side].frame[1] = 0;
    }

    if (invert(side, r.mode, axis)) {
        event->value = -event->value;
    }

    switch (r.mode) {
    case KOBITOKEY_BALL_CURSOR:
        event->value = cursor(side, event->value, axis, &r);
        return ZMK_INPUT_PROC_CONTINUE;
    case KOBITOKEY_BALL_SCROLL:
        return scroll(side, event, axis, &r, 0, state, true);
    case KOBITOKEY_BALL_KEYS:
        return keys(side, event, axis, &r, state);
    default:
        event->value = 0;
        return ZMK_INPUT_PROC_CONTINUE;
    }
}

/* ----- rotate: the angle from the page, on top of the driver's ----- */

/*
 * A turn needs both axes of a frame, and the sensor reports X and Y as two
 * events. So the frame is held back (both events stopped) until its sync,
 * turned, and reported again on the same device as REL_MISC and REL_DIAL,
 * which this role turns back into X and Y as they come round. Nothing else
 * in the chain touches those two codes. With no angle to add, events pass
 * as they are.
 */
static const int16_t sin_q15[91] = {0, 572, 1144, 1715, 2286, 2856, 3425, 3993, 4560, 5126, 5690, 6252, 6813, 7371, 7927, 8481, 9032, 9580, 10126, 10668, 11207, 11743, 12275, 12803, 13328, 13848, 14364, 14876, 15383, 15886, 16383, 16876, 17364, 17846, 18323, 18794, 19260, 19720, 20173, 20621, 21062, 21497, 21925, 22347, 22762, 23170, 23571, 23964, 24351, 24730, 25101, 25465, 25821, 26169, 26509, 26841, 27165, 27481, 27788, 28087, 28377, 28659, 28932, 29196, 29451, 29697, 29934, 30162, 30381, 30591, 30791, 30982, 31163, 31335, 31498, 31650, 31794, 31927, 32051, 32165, 32269, 32364, 32448, 32523, 32587, 32642, 32687, 32722, 32747, 32762, 32767};

static int32_t sin_deg(int d) {
    d %= 360;
    if (d < 0) {
        d += 360;
    }
    if (d <= 90) {
        return sin_q15[d];
    }
    if (d <= 180) {
        return sin_q15[180 - d];
    }
    if (d <= 270) {
        return -sin_q15[d - 180];
    }
    return -sin_q15[360 - d];
}

struct rot_state {
    int32_t x, y;
    int32_t rem[2];
    bool held;
};
static struct rot_state rs[KOBITOKEY_BALL_SIDES];

static int rotate(int side, struct input_event *event) {
    if (event->code == INPUT_REL_MISC) {
        event->code = INPUT_REL_X;
        return ZMK_INPUT_PROC_CONTINUE;
    }
    if (event->code == INPUT_REL_DIAL) {
        event->code = INPUT_REL_Y;
        return ZMK_INPUT_PROC_CONTINUE;
    }
    if (event->code != INPUT_REL_X && event->code != INPUT_REL_Y) {
        return ZMK_INPUT_PROC_CONTINUE;
    }
    struct rot_state *r = &rs[side];
    const int16_t d = rot_delta(side);
    if (!ROT_DEVICES || (d == 0 && !r->held)) {
        r->rem[0] = r->rem[1] = 0;
        return ZMK_INPUT_PROC_CONTINUE;
    }
    if (event->code == INPUT_REL_X) {
        r->x += event->value;
    } else {
        r->y += event->value;
    }
    r->held = true;
    if (!event->sync) {
        return ZMK_INPUT_PROC_STOP;
    }
#if ROT_DEVICES
    /* as the driver turns: x' = x cos - y sin, y' = x sin + y cos */
    const int32_t c = sin_deg(d + 90), sn = sin_deg(d);
    const int32_t x = r->x, y = r->y;
    const int32_t nx = scale(1, x * c - y * sn, 32767, &r->rem[0]);
    const int32_t ny = scale(1, x * sn + y * c, 32767, &r->rem[1]);
    input_report(rot_dev[side], INPUT_EV_REL, INPUT_REL_MISC, nx, false, K_NO_WAIT);
    input_report(rot_dev[side], INPUT_EV_REL, INPUT_REL_DIAL, ny, true, K_NO_WAIT);
#endif
    r->x = r->y = 0;
    r->held = false;
    return ZMK_INPUT_PROC_STOP;
}

static int ball_handle_event(const struct device *dev, struct input_event *event, uint32_t side,
                             uint32_t role, struct zmk_input_processor_state *state) {
    if (role == ROLE_ROTATE) {
        return event->type == INPUT_EV_REL && side < KOBITOKEY_BALL_SIDES
                   ? rotate(side, event)
                   : ZMK_INPUT_PROC_CONTINUE;
    }
    if (event->type != INPUT_EV_REL ||
        (event->code != INPUT_REL_X && event->code != INPUT_REL_Y) ||
        side >= KOBITOKEY_BALL_SIDES) {
        return ZMK_INPUT_PROC_CONTINUE;
    }
    const int axis = event->code == INPUT_REL_X ? 0 : 1;
    struct resolved r;

    switch (role) {
    case ROLE_ROUTE:
        return route(side, event, axis, state);
    case ROLE_CURSOR:
        resolve(side, &r);
        r.cpi = live[side].cpi;
        r.accel = live[side].accel;
        event->value = cursor(side, event->value, axis, &r);
        return ZMK_INPUT_PROC_CONTINUE;
    case ROLE_SCROLL:
    case ROLE_FINE:
        r.scroll_x = live[side].scroll_x;
        r.scroll_y = live[side].scroll_y;
        r.straight = !!(live[side].flags & KOBITOKEY_BALL_STRAIGHT);
        return scroll(side, event, axis, &r, role == ROLE_FINE, state, false);
    default:
        return ZMK_INPUT_PROC_CONTINUE;
    }
}

/* ---------- starting values for layers (children of the node) ---------- */

#define OV_U(node, prop, i, bit, field)                                                            \
    COND_CODE_1(DT_NODE_HAS_PROP(node, prop),                                                      \
                (if (DT_PROP_BY_IDX(node, prop, i)) {                                              \
                    l->side[i].ov |= (bit);                                                        \
                    l->side[i].field = DT_PROP_BY_IDX(node, prop, i);                              \
                }),                                                                                \
                ())
/* on/off overrides: 0 not overridden, 1 off, 2 on */
#define OV_B(node, prop, i, bit, field)                                                            \
    COND_CODE_1(DT_NODE_HAS_PROP(node, prop),                                                      \
                (if (DT_PROP_BY_IDX(node, prop, i)) {                                              \
                    l->side[i].ov |= (bit);                                                        \
                    l->side[i].field = DT_PROP_BY_IDX(node, prop, i) == 2;                         \
                }),                                                                                \
                ())
#define KEY_CELL(node, prop, k, cell)                                                              \
    COND_CODE_1(DT_PHA_HAS_CELL_AT_IDX(node, prop, k, cell), (DT_PHA_BY_IDX(node, prop, k, cell)), \
                (0))
#define KEY_ONE(k, node, prop, i)                                                                  \
    def_names[n][i][k] = DEVICE_DT_NAME(DT_PHANDLE_BY_IDX(node, prop, k));                         \
    l->side[i].keys[k].param1 = KEY_CELL(node, prop, k, param1);                                   \
    l->side[i].keys[k].param2 = KEY_CELL(node, prop, k, param2);
#define KEYS(node, prop, i)                                                                        \
    COND_CODE_1(DT_NODE_HAS_PROP(node, prop), (LISTIFY(4, KEY_ONE, (), node, prop, i)), ())
#define SIDE_INIT(node, i)                                                                         \
    l->side[i].mode = DT_PROP_BY_IDX(node, mode, i);                                               \
    OV_U(node, cpi, i, KOBITOKEY_BALL_OV_CPI, cpi)                                                 \
    OV_B(node, accel, i, KOBITOKEY_BALL_OV_ACCEL, accel)                                           \
    OV_B(node, straight_lock, i, KOBITOKEY_BALL_OV_STRAIGHT, straight)                             \
    OV_U(node, scroll_x, i, KOBITOKEY_BALL_OV_SCROLL_X, scroll_x)                                  \
    OV_U(node, scroll_y, i, KOBITOKEY_BALL_OV_SCROLL_Y, scroll_y)                                  \
    OV_U(node, tick, i, KOBITOKEY_BALL_OV_TICK, tick)
#define LAYER_INIT(node)                                                                           \
    {                                                                                              \
        const int n = DT_PROP(node, layer);                                                        \
        if (n < layers_count) {                                                                    \
            struct kobitokey_ball_layer *l = &def_layers[n];                                       \
            SIDE_INIT(node, 0)                                                                     \
            SIDE_INIT(node, 1)                                                                     \
            KEYS(node, right_bindings, 0)                                                          \
            KEYS(node, left_bindings, 1)                                                           \
            l->haptic_off = DT_PROP(node, haptic_off);                                             \
            COND_CODE_1(DT_NODE_HAS_PROP(node, led), (l->led = DT_PROP(node, led);), ())           \
        }                                                                                          \
    }

/* LED colors start from the rgbled widget's own settings. */
static void led_defaults(void) {
#ifdef CONFIG_RGBLED_WIDGET_LAYER_0_COLOR
    if (0 < LAYERS) {
        def_layers[0].led = CONFIG_RGBLED_WIDGET_LAYER_0_COLOR;
    }
#endif
#ifdef CONFIG_RGBLED_WIDGET_LAYER_1_COLOR
    if (1 < LAYERS) {
        def_layers[1].led = CONFIG_RGBLED_WIDGET_LAYER_1_COLOR;
    }
#endif
#ifdef CONFIG_RGBLED_WIDGET_LAYER_2_COLOR
    if (2 < LAYERS) {
        def_layers[2].led = CONFIG_RGBLED_WIDGET_LAYER_2_COLOR;
    }
#endif
#ifdef CONFIG_RGBLED_WIDGET_LAYER_3_COLOR
    if (3 < LAYERS) {
        def_layers[3].led = CONFIG_RGBLED_WIDGET_LAYER_3_COLOR;
    }
#endif
#ifdef CONFIG_RGBLED_WIDGET_LAYER_4_COLOR
    if (4 < LAYERS) {
        def_layers[4].led = CONFIG_RGBLED_WIDGET_LAYER_4_COLOR;
    }
#endif
#ifdef CONFIG_RGBLED_WIDGET_LAYER_5_COLOR
    if (5 < LAYERS) {
        def_layers[5].led = CONFIG_RGBLED_WIDGET_LAYER_5_COLOR;
    }
#endif
#ifdef CONFIG_RGBLED_WIDGET_LAYER_6_COLOR
    if (6 < LAYERS) {
        def_layers[6].led = CONFIG_RGBLED_WIDGET_LAYER_6_COLOR;
    }
#endif
#ifdef CONFIG_RGBLED_WIDGET_LAYER_7_COLOR
    if (7 < LAYERS) {
        def_layers[7].led = CONFIG_RGBLED_WIDGET_LAYER_7_COLOR;
    }
#endif
#ifdef CONFIG_RGBLED_WIDGET_LAYER_8_COLOR
    if (8 < LAYERS) {
        def_layers[8].led = CONFIG_RGBLED_WIDGET_LAYER_8_COLOR;
    }
#endif
#ifdef CONFIG_RGBLED_WIDGET_LAYER_9_COLOR
    if (9 < LAYERS) {
        def_layers[9].led = CONFIG_RGBLED_WIDGET_LAYER_9_COLOR;
    }
#endif
#ifdef CONFIG_RGBLED_WIDGET_LAYER_10_COLOR
    if (10 < LAYERS) {
        def_layers[10].led = CONFIG_RGBLED_WIDGET_LAYER_10_COLOR;
    }
#endif
#ifdef CONFIG_RGBLED_WIDGET_LAYER_11_COLOR
    if (11 < LAYERS) {
        def_layers[11].led = CONFIG_RGBLED_WIDGET_LAYER_11_COLOR;
    }
#endif
}

static int ball_init(const struct device *dev) {
    memset(def_layers, 0, sizeof(def_layers));
    for (int n = 0; n < LAYERS; n++) {
        for (int i = 0; i < KOBITOKEY_BALL_SIDES; i++) {
            /* values an override would start from, so a layer that turns one on
             * from the page has something sensible in it */
            def_layers[n].side[i].cpi = defaults[i].cpi;
            def_layers[n].side[i].accel = defaults[i].accel;
            def_layers[n].side[i].straight = !!(defaults[i].flags & KOBITOKEY_BALL_STRAIGHT);
            def_layers[n].side[i].scroll_x = defaults[i].scroll_x;
            def_layers[n].side[i].scroll_y = defaults[i].scroll_y;
            def_layers[n].side[i].tick = defaults[i].tick;
        }
    }
    led_defaults();
    DT_INST_FOREACH_CHILD(0, LAYER_INIT)

    def_global.auto_layer = DT_INST_PROP(0, auto_layer);
    def_global.auto_ms = DT_INST_PROP(0, auto_ms);
    def_global.haptic_scroll = DT_INST_PROP(0, haptic_scroll);

    use_defaults();
    for (int i = 0; i < KOBITOKEY_BALL_SIDES; i++) {
        k_work_init_delayable(&ks[i].work, keys_work_fn);
    }
    return 0;
}

static const struct zmk_input_processor_driver_api ball_api = {
    .handle_event = ball_handle_event,
};

DEVICE_DT_INST_DEFINE(0, ball_init, NULL, NULL, NULL, POST_KERNEL,
                      CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &ball_api);
