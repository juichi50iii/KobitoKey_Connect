/*
 * See kobitokey_prefs.h. Kept like the ball's settings: changes from the
 * page are used at once and kept by SAVE; the saved values carry a
 * fingerprint of the starting values, and a firmware built with other
 * starting values drops them at boot (the file wins).
 */

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log.h>

#include <kobitokey_prefs.h>

#if IS_ENABLED(CONFIG_RGBLED_WIDGET_SHOW_LAYER_COLORS) && \
    (!IS_ENABLED(CONFIG_ZMK_SPLIT) || IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL))
#include <zmk_rgbled_widget/widget.h>
#define REFRESH_LAYER_COLOR() rgbled_widget_refresh_layer_color()
#else
#define REFRESH_LAYER_COLOR()
#endif

LOG_MODULE_REGISTER(kobitokey_prefs, CONFIG_ZMK_LOG_LEVEL);

#define K(name, fallback) COND_CODE_1(IS_ENABLED(CONFIG_##name), (1), (fallback))
#ifdef CONFIG_KOBITOKEY_FOLD_CHARGE_COLOR
#define CHG_COLOR CONFIG_KOBITOKEY_FOLD_CHARGE_COLOR
#define CHGD_COLOR CONFIG_KOBITOKEY_FOLD_CHARGED_COLOR
#else
#define CHG_COLOR 3
#define CHGD_COLOR 2
#endif
#define KV(name, fallback) COND_CODE_1(IS_ENABLED(CONFIG_KOBITOKEY_HAPTIC), (CONFIG_##name), (fallback))
#ifdef CONFIG_KOBITOKEY_HAPTIC_COOLDOWN_SLOW_MS
#define COOL_MAX CONFIG_KOBITOKEY_HAPTIC_COOLDOWN_SLOW_MS
#define SLOW_SPEED CONFIG_KOBITOKEY_HAPTIC_COOLDOWN_SLOW_SPEED
#define FAST_SPEED CONFIG_KOBITOKEY_HAPTIC_COOLDOWN_FAST_SPEED
#else
#define COOL_MAX 120
#define SLOW_SPEED 60
#define FAST_SPEED 350
#endif
#ifdef CONFIG_KOBITOKEY_GESTUREPAD_HAPTIC_EFFECT
#define PAD_TICK CONFIG_KOBITOKEY_GESTUREPAD_HAPTIC_EFFECT
#define PAD_ARM CONFIG_KOBITOKEY_GESTUREPAD_ZONE_HAPTIC_EFFECT
#define PAD_LOCK CONFIG_KOBITOKEY_GESTUREPAD_LOCK_HAPTIC_EFFECT
#define PAD_FLICK CONFIG_KOBITOKEY_GESTUREPAD_FLICK_HAPTIC_EFFECT
#else
#define PAD_TICK 25
#define PAD_ARM 2
#define PAD_LOCK 2
#define PAD_FLICK 2
#endif
#ifdef CONFIG_KOBITOKEY_SLEEP_MIN
#define SLEEP_MIN CONFIG_KOBITOKEY_SLEEP_MIN
#else
#define SLEEP_MIN 0
#endif

static const struct kobitokey_prefs defaults = {
    .show_layers = K(RGBLED_WIDGET_SHOW_LAYER_COLORS, 0),
    .charge_on = K(KOBITOKEY_FOLD_CHARGE_LED, 0),
    .charging = CHG_COLOR,
    .charged = CHGD_COLOR,
    .hap_scroll = KV(KOBITOKEY_HAPTIC_EFFECT, 26),
    .hap_boot_long = KV(KOBITOKEY_HAPTIC_BOOT_EFFECT_LONG, 50),
    .hap_boot_short = KV(KOBITOKEY_HAPTIC_BOOT_EFFECT_SHORT, 2),
    .hap_usb = KV(KOBITOKEY_HAPTIC_USB_EFFECT, 2),
    .hap_pad_tick = PAD_TICK,
    .hap_pad_arm = PAD_ARM,
    .hap_pad_lock = PAD_LOCK,
    .hap_pad_flick = PAD_FLICK,
    .by_distance = K(KOBITOKEY_HAPTIC_TICK_BY_DISTANCE, 0),
    .sleep_min = SLEEP_MIN,
    .cool_min = KV(KOBITOKEY_HAPTIC_COOLDOWN_MS, 50),
    .cool_max = COOL_MAX,
    .slow_speed = SLOW_SPEED,
    .fast_speed = FAST_SPEED,
};

static struct kobitokey_prefs live, saved;
static bool loaded;

static void tidy(struct kobitokey_prefs *p) {
    p->show_layers = !!p->show_layers;
    p->charge_on = !!p->charge_on;
    p->charging &= 7;
    p->charged &= 7;
    p->by_distance = !!p->by_distance;
    p->sleep_min = MIN(p->sleep_min, KOBITOKEY_SLEEP_CODE_MAX); /* V287: 121〜125 は時間(kobitokey_sleep_minutes) */
    p->cool_min = CLAMP(p->cool_min, 20, 1000);
    p->cool_max = CLAMP(p->cool_max, p->cool_min, 2000);
    p->fast_speed = MAX(p->fast_speed, p->slow_speed + 1);
}

static uint32_t fingerprint(void) {
    const uint8_t *b = (const uint8_t *)&defaults;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < sizeof(defaults); i++) {
        h = (h ^ b[i]) * 16777619u;
    }
#if IS_ENABLED(CONFIG_ZMK_SPLIT) && !IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
    /* The left kept broken pad buzzes (0) from the V124 link; a reflash of
     * the left now drops what it saved, and the right sends them again. */
    h = (h ^ 0x7e) * 16777619u;
#endif
    return h;
}

static void use_defaults(void) {
    live = saved = defaults;
}

/* ---------- settings ---------- */

static struct kobitokey_prefs loaded_v;
static bool loaded_v_found;
static uint32_t loaded_fp;
static bool loaded_fp_found;

static int prefs_set_cb(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg) {
    if (settings_name_steq(name, "v", NULL) && len == sizeof(loaded_v)) {
        loaded_v_found = read_cb(cb_arg, &loaded_v, sizeof(loaded_v)) == sizeof(loaded_v);
    } else if (settings_name_steq(name, "fp", NULL) && len == sizeof(loaded_fp)) {
        loaded_fp_found = read_cb(cb_arg, &loaded_fp, sizeof(loaded_fp)) == sizeof(loaded_fp);
    }
    return 0;
}

static int prefs_commit_cb(void) {
    if (!loaded) {
        use_defaults();
    }
    loaded = true;
    if (loaded_v_found) {
        if (loaded_fp_found && loaded_fp == fingerprint()) {
            tidy(&loaded_v);
            live = saved = loaded_v;
        } else {
            LOG_INF("firmware defaults changed: dropping saved prefs");
        }
        loaded_v_found = false;
    }
    REFRESH_LAYER_COLOR();
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(kobitokey_prefs, "kcpref", NULL, prefs_set_cb, prefs_commit_cb,
                               NULL);

const struct kobitokey_prefs *kobitokey_prefs(void) {
    if (!loaded) {
        if (!k_is_pre_kernel() && !k_is_in_isr()) {
            /* Too early for the main settings load: read just ours. */
            if (settings_subsys_init() == 0) {
                settings_load_subtree("kcpref");
            }
        }
        if (!loaded) {
            return &defaults;
        }
    }
    return &live;
}

int kobitokey_prefs_set(const struct kobitokey_prefs *p) {
    (void)kobitokey_prefs();
    if (!loaded) {
        use_defaults();
        loaded = true;
    }
    struct kobitokey_prefs t = *p;
    tidy(&t);
    live = t;
    REFRESH_LAYER_COLOR();
    return 0;
}

bool kobitokey_prefs_unsaved(void) { return loaded && memcmp(&live, &saved, sizeof(live)) != 0; }

int kobitokey_prefs_save(void) {
    uint32_t fp = fingerprint();
    int ret = settings_save_one("kcpref/v", &live, sizeof(live));
    if (ret == 0) {
        ret = settings_save_one("kcpref/fp", &fp, sizeof(fp));
    }
    if (ret == 0) {
        saved = live;
    }
    return ret;
}

int kobitokey_prefs_discard(void) {
    live = saved;
    REFRESH_LAYER_COLOR();
    return 0;
}

int kobitokey_prefs_reset(void) {
    use_defaults();
    loaded = true;
    settings_delete("kcpref/fp");
    REFRESH_LAYER_COLOR();
    return settings_delete("kcpref/v");
}

bool kobitokey_prefs_charge_custom(void) {
    const struct kobitokey_prefs *p = kobitokey_prefs();
    return p->charge_on != defaults.charge_on || p->charging != defaults.charging ||
           p->charged != defaults.charged;
}

/* ---------- wire ---------- */

void kobitokey_prefs_to_wire(const struct kobitokey_prefs *p, uint8_t *o) {
    o[0] = p->show_layers;
    o[1] = p->charge_on;
    o[2] = p->charging;
    o[3] = p->charged;
    o[4] = p->hap_scroll;
    o[5] = p->hap_boot_long;
    o[6] = p->hap_boot_short;
    o[7] = p->hap_usb;
    o[8] = p->hap_pad_tick;
    o[9] = p->hap_pad_arm;
    o[10] = p->hap_pad_lock;
    o[11] = p->hap_pad_flick;
    o[12] = p->by_distance;
#if IS_ENABLED(CONFIG_KOBITOKEY_SLEEP)
    o[13] = KOBITOKEY_PREFS_SLEEP_BIT | p->sleep_min;
#else
    o[13] = 0; /* V288: 眠りの機能が無い(ページは「電源を切る」の欄を出さない) */
#endif
    sys_put_le16(p->cool_min, o + 14);
    sys_put_le16(p->cool_max, o + 16);
    sys_put_le16(p->slow_speed, o + 18);
    sys_put_le16(p->fast_speed, o + 20);
}

void kobitokey_prefs_from_wire(const uint8_t *i, struct kobitokey_prefs *p) {
    *p = (struct kobitokey_prefs){
        .show_layers = i[0],
        .charge_on = i[1],
        .charging = i[2],
        .charged = i[3],
        .hap_scroll = i[4],
        .hap_boot_long = i[5],
        .hap_boot_short = i[6],
        .hap_usb = i[7],
        .hap_pad_tick = i[8],
        .hap_pad_arm = i[9],
        .hap_pad_lock = i[10],
        .hap_pad_flick = i[11],
        .by_distance = i[12],
        /* a page or half that does not know the sleep timer sends 0: keep the starting value */
        .sleep_min = (i[13] & KOBITOKEY_PREFS_SLEEP_BIT) ? (i[13] & ~KOBITOKEY_PREFS_SLEEP_BIT) : SLEEP_MIN,
        .cool_min = sys_get_le16(i + 14),
        .cool_max = sys_get_le16(i + 16),
        .slow_speed = sys_get_le16(i + 18),
        .fast_speed = sys_get_le16(i + 20),
    };
}

/* ---------- the other half ----------
 *
 * The page only talks to the right half; the left buzzes for its own ball and
 * pad and shows its own charge colour, so the right hands it the same values
 * (kobitokey_peer.h). The right's scroll buzz switch (ball globals) turns the
 * left's scroll buzz off too. The pad's zones go along at the same moments
 * (kobitokey_pad_peer_out, in the gesture pad).
 */
#include <kobitokey_peer.h>

#if IS_ENABLED(CONFIG_ZMK_SPLIT) && IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)

#include <zmk/event_manager.h>
#include <zmk/events/split_peripheral_status_changed.h>
#if IS_ENABLED(CONFIG_KOBITOKEY_BALL)
#include <kobitokey_ball.h>
#endif

__weak void kobitokey_pad_peer_out(bool keep) {}

static void peer_work_fn(struct k_work *work) {
    const struct kobitokey_prefs *p = kobitokey_prefs();
    bool scroll_on = true, keep = !kobitokey_prefs_unsaved();
#if IS_ENABLED(CONFIG_KOBITOKEY_BALL)
    scroll_on = kobitokey_ball_global_get()->haptic_scroll;
    keep = keep && !kobitokey_ball_unsaved();
#endif
    uint8_t w[KOBITOKEY_PREFS_WIRE] = {0};
    if (keep && scroll_on && memcmp(p, &defaults, sizeof(defaults)) == 0) {
        kobitokey_peer_send(KC_PEER_PREFS, KC_PEER_KEEP | KC_PEER_DEFAULTS, w);
    } else {
        kobitokey_prefs_to_wire(p, w);
        if (!scroll_on) {
            w[4] = 0;
        }
        kobitokey_peer_send(KC_PEER_PREFS, keep ? KC_PEER_KEEP : 0, w);
    }
    kobitokey_pad_peer_out(keep);
}
static K_WORK_DELAYABLE_DEFINE(peer_work, peer_work_fn);
static K_WORK_DELAYABLE_DEFINE(peer_work_again, peer_work_fn);

void kobitokey_prefs_sync_peer(void) { k_work_reschedule(&peer_work, K_MSEC(50)); }

/* After the left (re)connects, once the link has found its way to behaviors;
 * and once more a little later, in case the first went while the link was
 * still settling. */
static int peer_listener(const zmk_event_t *eh) {
    const struct zmk_split_peripheral_status_changed *ev = as_zmk_split_peripheral_status_changed(eh);
    if (ev && ev->connected) {
        k_work_reschedule(&peer_work, K_SECONDS(3));
        k_work_reschedule(&peer_work_again, K_SECONDS(10));
    }
    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(kobitokey_prefs_peer, peer_listener);
ZMK_SUBSCRIPTION(kobitokey_prefs_peer, zmk_split_peripheral_status_changed);

#elif IS_ENABLED(CONFIG_ZMK_SPLIT)

/* Arrives in the Bluetooth thread; the flash work goes to the work queue. */
static struct kobitokey_prefs peer_new;
static uint8_t peer_flags;

static void peer_apply_fn(struct k_work *work) {
    (void)kobitokey_prefs();
    if (!loaded) {
        use_defaults();
        loaded = true;
    }
    if (peer_flags & KC_PEER_DEFAULTS) {
        if (memcmp(&live, &defaults, sizeof(live)) != 0 || memcmp(&saved, &defaults, sizeof(saved)) != 0) {
            LOG_INF("the other half is at its starting values: so is this one");
            kobitokey_prefs_reset();
        }
        return;
    }
    kobitokey_prefs_set(&peer_new);
    if ((peer_flags & KC_PEER_KEEP) && kobitokey_prefs_unsaved()) {
        LOG_INF("keeping the values from the other half");
        kobitokey_prefs_save();
    }
}
static K_WORK_DEFINE(peer_apply, peer_apply_fn);

void kobitokey_prefs_peer_in(uint8_t flags, const uint8_t *buf) {
    peer_flags = flags;
    if (buf) {
        struct kobitokey_prefs p;
        kobitokey_prefs_from_wire(buf, &p);
        const uint32_t k = CONFIG_KOBITOKEY_PREFS_PEER_SPEED_SCALE;
        p.slow_speed = MIN((uint32_t)p.slow_speed * k, UINT16_MAX);
        p.fast_speed = MIN((uint32_t)p.fast_speed * k, UINT16_MAX);
        peer_new = p;
    }
    k_work_submit(&peer_apply);
}

void kobitokey_prefs_sync_peer(void) {}

#else

void kobitokey_prefs_sync_peer(void) {}

#endif
