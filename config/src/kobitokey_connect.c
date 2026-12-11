/*
 * KobitoKey Connect: the settings page talks to the keyboard through this.
 *
 * One Bluetooth service with one characteristic. The page writes a request
 * to it and then reads the answer back from the same characteristic. Reads
 * may be long (up to 512 bytes), which carries a whole layer of the keymap
 * in one go; the page's browser does the long read on its own.
 *
 * The keymap itself is ZMK's: bindings are changed with
 * zmk_keymap_set_layer_binding_at_idx() and kept with
 * zmk_keymap_save_changes(), the same calls ZMK Studio uses. Studio's own ways
 * in (Bluetooth, USB) are closed: this is the only way in.
 *
 * Saved changes outrank the keymap file -- that is what made Studio a pain:
 * edit the file, flash it, and the old saved keys are still there. So a
 * fingerprint of the keymap that was built into the firmware is kept next
 * to the saved changes. If a flashed firmware carries a different keymap,
 * the saved changes are dropped at boot and the file wins. Flashing the same
 * keymap again (only ball or haptic settings changed) keeps them.
 *
 * Mac and Windows will not let a browser talk Bluetooth to a keyboard the
 * system already holds as a keyboard, so the same requests also come over
 * USB, as a serial port (kobitokey_connect_usb.c). There each request and
 * each answer is framed as [0xA5][length(2)][bytes].
 *
 * Everything is little-endian. Requests are [op][args...]; answers are
 * [op][status][data...], status 0 meaning done.
 *
 *   0x01 INFO       -> proto, keymap length, layers, features, fingerprint(4), name
 *   0x02 BEHAVIORS  start -> total, count, then count x (local id(2), len, name)
 *   0x03 LAYER      layer, start -> layer, keys, start, count, then count x (local id(2), p1(4), p2(4))
 *                   (a layer of 55 keys does not fit in one answer: the page asks again
 *                   from start + count)
 *   0x04 SET        layer, position, local id(2), p1(4), p2(4)
 *   0x05 SAVE       (runs on the system work queue; poll STATUS)
 *   0x06 DISCARD    back to what is saved (work queue)
 *   0x07 STATUS     -> unsaved, busy, last error(2)
 *   0x08 RESET      back to the keymap file (work queue)
 *   0x09 NAMES      -> layer names, each ended by a zero byte
 *   0x0A BALL       -> sides, then per side the ball numbers (17 bytes, below)
 *   0x0B BALL_SET   side, ball numbers -> used at once; kept by SAVE
 *
 * Ball numbers: cpi(2) slow speed(2) fast speed(2) slow gain‰(2) fast gain‰(2)
 * accel(1) exponent(1) scroll 1/x(1) scroll 1/y(1) flags(1: invert x, invert y,
 * no sideways, straight-lock) tick(1) angle(1, signed degrees as the page shows
 * it). BALL_SET also takes the 16 bytes without the angle (an older page).
 * SAVE, DISCARD and RESET cover the ball too.
 *
 *   0x0C LAYER_BALL     layer -> layer, layers, right(49), left(49), led, no-buzz
 *   0x0D LAYER_BALL_SET layer, side, record(49)
 *   0x0E LAYER_MISC_SET layer, led, no-buzz
 *   0x0F GLOBAL         -> auto layer(i8, -1 none), auto ms(2), scroll buzz
 *   0x10 GLOBAL_SET     auto layer, auto ms(2), scroll buzz
 *   0x11 LAYER_NAME_SET layer, length, name
 *   0x12 PREFS          -> LED and buzz settings (22 bytes, kobitokey_prefs.h)
 *   0x13 PREFS_SET      the 22 bytes -> used at once; kept by SAVE
 *   0x15 PAD            side -> side, then the pad's zones (kobitokey_pad.h)
 *   0x16 PAD_SET        side, count, tick, hold ms(2), tap ms(2), double-tap ms(2)
 *                       -> the zones sent by PAD_ZONE_SET (and the rest as they
 *                       were) in use at once; kept by SAVE
 *   0x17 PAD_ZONE_SET   side, zone, mode, unlock, colour, 3 x (local id(2), p1(4), p2(4))
 *   0x14 BUZZ           effect, gap ms(2) -> plays it once on this half (twice
 *                       with that gap between when the gap is not 0)
 *   0x18 COMBOS         -> max, keys per combo, count, then count x combo (17 bytes:
 *                       keys(1) positions(4) ms(2) local id(2) p1(4) p2(4))
 *   0x19 COMBO_SET      index, combo(17) -> staged
 *   0x1A COMBO_COMMIT   count -> the first count staged combos in use; kept by SAVE
 *                       (a firmware without these answers "unknown op")
 *   0x1B LAYERS         -> layers in use, layer slots, in order (1 when the layers in use
 *                       are slots 0.. in that order; the page then may add or remove)
 *   0x1C LAYER_COUNT    count -> use slots 0..count-1 (the spare ones are the keymap's
 *                       status = "reserved" layers); kept by SAVE
 *   0x1D PAD_LAYER      slot -> slot, slots, layer+1 (0 empty), side, count, then count x
 *                       zone (mode, unlock, colour, 3 x key(10)) (kobitokey_pad.h)
 *   0x1E PAD_LAYER_ZONE_SET slot, zone, mode, unlock, colour, 3 x key(10) -> staged
 *   0x1F PAD_LAYER_SET  slot, layer+1 (0 to empty it), side, count -> in use; kept by SAVE
 *
 *   0x21 CLICK_LOCK     -> drag lock ms(2), 0 = off, buttons(1: bit 0 left, 1 right,
 *                       2 middle) (a firmware without it answers "unknown op")
 *   0x22 CLICK_LOCK_SET ms(2) [buttons(1), kept as is when left out] -> used at once;
 *                       kept by SAVE
 *   0x23 HOLD_TAP_TERM  -> tapping term ms(2) of every hold-tap (&mt, &lt ...), 0 = the
 *                       firmware's own (200), then quick-tap(2): 0 = firmware's own (200),
 *                       1 = off, else ms (needs the ZMK patch to take effect)
 *   0x24 HOLD_TAP_TERM_SET ms(2), 0 or 100..1000 [quick-tap(2), 0 / 1 / 50..1000; kept as
 *                       is when left out] -> used at once; kept by SAVE
 *
 * Layer record: mode(1: 0 same as below, 1 cursor, 2 scroll, 3 keys, 4 off),
 * overrides(1: cpi, accel, straight, scroll y, scroll x, tick), cpi(2),
 * accel(1), straight(1), scroll 1/x(1), scroll 1/y(1), tick(1), then the
 * four keys of keys mode (left, right, down, up) as local id(2) p1(4) p2(4).
 */

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>

#include <drivers/behavior.h>
#include <zmk/behavior.h>
#include <zmk/keymap.h>
#include <zmk/matrix.h>

#include <kobitokey_layers.h>

#if IS_ENABLED(CONFIG_KOBITOKEY_BALL)
#include <kobitokey_ball.h>
#endif
#if IS_ENABLED(CONFIG_KOBITOKEY_PREFS)
#include <kobitokey_prefs.h>
#endif
#if IS_ENABLED(CONFIG_KOBITOKEY_HAPTIC)
#include <kobitokey_haptic.h>
#endif
#if IS_ENABLED(CONFIG_KOBITOKEY_GESTUREPAD)
#include <kobitokey_pad.h>
#endif
#if IS_ENABLED(CONFIG_KOBITOKEY_COMBO)
#include <kobitokey_combo.h>
#endif

#if IS_ENABLED(CONFIG_KOBITOKEY_SLEEP)
#include <kobitokey_sleep.h> /* the page using it counts as using the keyboard */
#endif
#if IS_ENABLED(CONFIG_ZMK_POINTING)
#include <kobitokey_click_lock.h> /* drag lock */
#endif
#include <kobitokey_hold_tap_term.h> /* tapping term */
#if IS_ENABLED(CONFIG_KOBITOKEY_WATCH)
#include <kobitokey_watch.h>
#endif
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(kobitokey_connect, CONFIG_ZMK_LOG_LEVEL);

#define KC_PROTO 3

/* "KobitoKeyConnect" in ASCII, last byte = which one */
#define KC_SVC_UUID BT_UUID_128_ENCODE(0x4b6f6269, 0x746f, 0x4b65, 0x7943, 0x6f6e6e656300)
#define KC_RPC_UUID BT_UUID_128_ENCODE(0x4b6f6269, 0x746f, 0x4b65, 0x7943, 0x6f6e6e656301)

enum {
    KC_OP_INFO = 0x01,
    KC_OP_BEHAVIORS = 0x02,
    KC_OP_LAYER = 0x03,
    KC_OP_SET = 0x04,
    KC_OP_SAVE = 0x05,
    KC_OP_DISCARD = 0x06,
    KC_OP_STATUS = 0x07,
    KC_OP_RESET = 0x08,
    KC_OP_NAMES = 0x09,
    KC_OP_BALL = 0x0A,
    KC_OP_BALL_SET = 0x0B,
    KC_OP_LAYER_BALL = 0x0C,
    KC_OP_LAYER_BALL_SET = 0x0D,
    KC_OP_LAYER_MISC_SET = 0x0E,
    KC_OP_GLOBAL = 0x0F,
    KC_OP_GLOBAL_SET = 0x10,
    KC_OP_LAYER_NAME_SET = 0x11,
    KC_OP_PREFS = 0x12,
    KC_OP_PREFS_SET = 0x13,
    KC_OP_BUZZ = 0x14,
    KC_OP_PAD = 0x15,
    KC_OP_PAD_SET = 0x16,
    KC_OP_PAD_ZONE_SET = 0x17,
    KC_OP_COMBOS = 0x18,
    KC_OP_COMBO_SET = 0x19,
    KC_OP_COMBO_COMMIT = 0x1A,
    KC_OP_LAYERS = 0x1B,
    KC_OP_LAYER_COUNT = 0x1C,
    KC_OP_PAD_LAYER = 0x1D,
    KC_OP_PAD_LAYER_ZONE_SET = 0x1E,
    KC_OP_PAD_LAYER_SET = 0x1F,
    KC_OP_WATCH = 0x20, /* 動作確認の見張り [0x20, 1 頼む / 0 止める] → [いま効いているレイヤー] */
    KC_OP_CLICK_LOCK = 0x21,     /* ドラッグロック */
    KC_OP_CLICK_LOCK_SET = 0x22,
    KC_OP_HOLD_TAP_TERM = 0x23,  /* 長押し・連打の判定時間 */
    KC_OP_HOLD_TAP_TERM_SET = 0x24,
};

#define KC_LAYER_REC 49

#define KC_BALL_BYTES 16

enum {
    KC_OK = 0,
    KC_ERR_ARGS = 1,
    KC_ERR_UNKNOWN_OP = 2,
    KC_ERR_BEHAVIOR = 3,
    KC_ERR_KEYMAP = 4,
    KC_ERR_BUSY = 5,
};

#define KC_RESP_MAX 512

static uint8_t resp[KC_RESP_MAX];
static uint16_t resp_len;

/* Work that touches flash runs on the system work queue, not in the
 * Bluetooth thread that delivers the write. */
static atomic_t busy;
static int16_t last_err;
static uint8_t pending_op;

static void kc_work_fn(struct k_work *work) {
    int ret = 0;
    switch (pending_op) {
    case KC_OP_SAVE:
        ret = zmk_keymap_save_changes();
#if IS_ENABLED(CONFIG_KOBITOKEY_BALL)
        if (ret >= 0 && kobitokey_ball_unsaved()) {
            ret = kobitokey_ball_save();
        }
#endif
#if IS_ENABLED(CONFIG_KOBITOKEY_PREFS)
        if (ret >= 0 && kobitokey_prefs_unsaved()) {
            ret = kobitokey_prefs_save();
        }
#endif
#if IS_ENABLED(CONFIG_KOBITOKEY_GESTUREPAD)
        if (ret >= 0 && kobitokey_pad_unsaved()) {
            ret = kobitokey_pad_save();
        }
#endif
#if IS_ENABLED(CONFIG_KOBITOKEY_COMBO)
        if (ret >= 0 && kobitokey_combo_unsaved()) {
            ret = kobitokey_combo_save();
        }
#endif
#if IS_ENABLED(CONFIG_ZMK_POINTING)
        if (ret >= 0 && kobitokey_click_lock_unsaved()) {
            ret = kobitokey_click_lock_save();
        }
#endif
        if (ret >= 0 && kobitokey_hold_tap_term_unsaved()) {
            ret = kobitokey_hold_tap_term_save();
        }
        break;
    case KC_OP_DISCARD:
        ret = zmk_keymap_discard_changes();
#if IS_ENABLED(CONFIG_KOBITOKEY_BALL)
        kobitokey_ball_discard();
#endif
#if IS_ENABLED(CONFIG_KOBITOKEY_PREFS)
        kobitokey_prefs_discard();
#endif
#if IS_ENABLED(CONFIG_KOBITOKEY_GESTUREPAD)
        kobitokey_pad_discard();
#endif
#if IS_ENABLED(CONFIG_KOBITOKEY_COMBO)
        kobitokey_combo_discard();
#endif
#if IS_ENABLED(CONFIG_ZMK_POINTING)
        kobitokey_click_lock_discard();
#endif
        kobitokey_hold_tap_term_discard();
        break;
    case KC_OP_RESET:
        ret = zmk_keymap_reset_settings();
#if IS_ENABLED(CONFIG_KOBITOKEY_BALL)
        kobitokey_ball_reset();
#endif
#if IS_ENABLED(CONFIG_KOBITOKEY_PREFS)
        kobitokey_prefs_reset();
#endif
#if IS_ENABLED(CONFIG_KOBITOKEY_GESTUREPAD)
        kobitokey_pad_reset();
#endif
#if IS_ENABLED(CONFIG_KOBITOKEY_COMBO)
        kobitokey_combo_reset();
#endif
#if IS_ENABLED(CONFIG_ZMK_POINTING)
        kobitokey_click_lock_reset();
#endif
        kobitokey_hold_tap_term_reset();
        break;
    }
    last_err = ret < 0 ? ret : 0;
    LOG_INF("op %02x done (%d)", pending_op, ret);
#if IS_ENABLED(CONFIG_KOBITOKEY_PREFS)
    kobitokey_prefs_sync_peer(); /* the left keeps them once nothing is unsaved */
#endif
    atomic_set(&busy, 0);
}
static K_WORK_DEFINE(kc_work, kc_work_fn);

/* ---------- keymap fingerprint ---------- */

static uint32_t fp_built; /* the keymap that came with this firmware */
static uint32_t fp_saved;
static bool fp_saved_found;

static uint32_t fnv1a(uint32_t h, const void *data, size_t len) {
    const uint8_t *p = data;
    while (len--) {
        h ^= *p++;
        h *= 16777619u;
    }
    return h;
}

static int kc_fp_init(void) {
    uint32_t h = 2166136261u;
    /* only the layers the firmware starts with (not the spare ones) */
    for (int l = 0; l < MIN(KOBITOKEY_STOCK_LAYERS, ZMK_KEYMAP_LAYERS_LEN); l++) {
        for (int k = 0; k < ZMK_KEYMAP_LEN; k++) {
            const struct zmk_behavior_binding *b = zmk_keymap_get_layer_binding_at_idx(l, k);
            if (!b) {
                continue;
            }
            if (b->behavior_dev) {
                h = fnv1a(h, b->behavior_dev, strlen(b->behavior_dev));
            }
            h = fnv1a(h, &b->param1, sizeof(b->param1));
            h = fnv1a(h, &b->param2, sizeof(b->param2));
        }
    }
    fp_built = h;
    return 0;
}
/* After keymap_init (which, with Studio, copies the stock keymap in) and
 * before main() loads the saved changes over it. */
SYS_INIT(kc_fp_init, APPLICATION, 99);

static void kc_fp_work_fn(struct k_work *work) {
    if (fp_saved_found && fp_saved == fp_built) {
        return;
    }
    LOG_INF("keymap in firmware changed (%08x -> %08x): dropping saved keymap changes",
            fp_saved, fp_built);
    zmk_keymap_reset_settings();
    settings_save_one("kc/fp", &fp_built, sizeof(fp_built));
}
static K_WORK_DELAYABLE_DEFINE(kc_fp_work, kc_fp_work_fn);

static int kc_settings_set(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg) {
    if (settings_name_steq(name, "fp", NULL) && len == sizeof(fp_saved)) {
        if (read_cb(cb_arg, &fp_saved, sizeof(fp_saved)) == sizeof(fp_saved)) {
            fp_saved_found = true;
        }
    }
    return 0;
}

static int kc_settings_commit(void) {
    k_work_schedule(&kc_fp_work, K_MSEC(500));
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(kobitokey_connect, "kc", NULL, kc_settings_set, kc_settings_commit,
                               NULL);

/* ---------- requests ---------- */

static void put_u16(uint8_t **p, uint16_t v) {
    sys_put_le16(v, *p);
    *p += 2;
}
static void put_u32(uint8_t **p, uint32_t v) {
    sys_put_le32(v, *p);
    *p += 4;
}

static uint8_t features(void) {
    uint8_t f = 0;
    if (IS_ENABLED(CONFIG_KOBITOKEY_HAPTIC)) {
        f |= BIT(0);
    }
    if (IS_ENABLED(CONFIG_KOBITOKEY_GESTUREPAD)) {
        f |= BIT(1);
    }
    if (IS_ENABLED(CONFIG_KOBITOKEY_FOLD_SENSE)) {
        f |= BIT(2);
    }
    if (IS_ENABLED(CONFIG_KOBITOKEY_BALL)) {
        f |= BIT(3) | BIT(4); /* ball numbers, per-layer ball / LED / auto layer */
    }
    if (IS_ENABLED(CONFIG_KOBITOKEY_PREFS)) {
        f |= BIT(5); /* LED and buzz settings */
    }
    if (IS_ENABLED(CONFIG_KOBITOKEY_HAPTIC)) {
        f |= BIT(6); /* the page's "try" button */
    }
    if (IS_ENABLED(CONFIG_KOBITOKEY_GESTUREPAD)) {
        f |= BIT(7); /* the pads' zones */
    }
    return f;
}

/* Layers in use, if they are slots 0.. in order (else -1). */
static int layers_in_order(void) {
    int n = 0;
    for (int i = 0; i < ZMK_KEYMAP_LAYERS_LEN; i++) {
        zmk_keymap_layer_id_t id = zmk_keymap_layer_index_to_id(i);
        if (id == ZMK_KEYMAP_LAYER_ID_INVAL) {
            break;
        }
        if (id != i) {
            return -1;
        }
        n++;
    }
    return n;
}

#if IS_ENABLED(CONFIG_KOBITOKEY_HAPTIC) && IS_ENABLED(CONFIG_ZMK_SPLIT) &&                       \
    IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
/*
 * KC_OP_BUZZ の5バイト目 bit1 で左手も鳴らす。
 * 左手へは、長押しの手ごたえと同じ hap_tick 経由(左右の間は behavior を名前で呼ぶ口しか無い)。
 * 左手のファームはそのままでよい。分割リンクへは work から送る。
 */
#include <zmk/split/central.h>
static atomic_t left_fx;
static void left_buzz_fn(struct k_work *work) {
    const uint8_t fx = (uint8_t)atomic_set(&left_fx, 0);
    if (!fx) {
        return;
    }
    struct zmk_behavior_binding binding = {.behavior_dev = "hap_tick", .param1 = fx, .param2 = 0};
    for (int src = 0; src < ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT; src++) {
        struct zmk_behavior_binding_event ev = {
            .position = 0, .timestamp = k_uptime_get(), .source = src};
        int err = zmk_split_central_invoke_behavior(src, &binding, ev, true);
        if (err) {
            LOG_DBG("left buzz: %d", err);
        }
    }
}
static K_WORK_DEFINE(left_buzz_work, left_buzz_fn);
static void buzz_left(uint8_t fx) {
    atomic_set(&left_fx, fx);
    k_work_submit(&left_buzz_work);
}
#else
static inline void buzz_left(uint8_t fx) { ARG_UNUSED(fx); }
#endif

static void handle(const uint8_t *req, uint16_t len) {
    uint8_t op = req[0];
    /* resp[] is shared by the Bluetooth and the USB way in. */
    uint8_t *p = resp + 2;
    uint8_t st = KC_OK;

#if IS_ENABLED(CONFIG_KOBITOKEY_SLEEP)
    kobitokey_sleep_kick();
#endif
    switch (op) {
    case KC_OP_INFO: {
        *p++ = KC_PROTO;
        *p++ = ZMK_KEYMAP_LEN;
        *p++ = ZMK_KEYMAP_LAYERS_LEN;
        *p++ = features();
        put_u32(&p, fp_built);
        const char *name = CONFIG_ZMK_KEYBOARD_NAME;
        size_t n = MIN(strlen(name), 32);
        *p++ = n;
        memcpy(p, name, n);
        p += n;
        break;
    }
    case KC_OP_BEHAVIORS: {
        uint8_t start = len > 1 ? req[1] : 0, total = 0, count = 0;
        uint8_t *hdr = p;
        p += 2;
        STRUCT_SECTION_FOREACH(zmk_behavior_local_id_map, item) {
            if (total++ < start) {
                continue;
            }
            const char *name = item->device->name;
            size_t n = MIN(strlen(name), 40);
            if (p + 3 + n > resp + KC_RESP_MAX) {
                continue; /* the page asks again from start + count */
            }
            put_u16(&p, item->local_id);
            *p++ = n;
            memcpy(p, name, n);
            p += n;
            count++;
        }
        hdr[0] = total;
        hdr[1] = count;
        break;
    }
    case KC_OP_LAYER: {
        if (len < 2 || req[1] >= ZMK_KEYMAP_LAYERS_LEN) {
            st = KC_ERR_ARGS;
            break;
        }
        uint8_t layer = req[1], start = len > 2 ? req[2] : 0;
        uint8_t count = MIN(ZMK_KEYMAP_LEN - MIN(start, ZMK_KEYMAP_LEN), (KC_RESP_MAX - 6) / 10);
        *p++ = layer;
        *p++ = ZMK_KEYMAP_LEN;
        *p++ = start;
        *p++ = count;
        for (int k = start; k < start + count; k++) {
            const struct zmk_behavior_binding *b = zmk_keymap_get_layer_binding_at_idx(layer, k);
            uint16_t id = (b && b->behavior_dev) ? zmk_behavior_get_local_id(b->behavior_dev) : 0;
            put_u16(&p, id);
            put_u32(&p, b ? b->param1 : 0);
            put_u32(&p, b ? b->param2 : 0);
        }
        break;
    }
    case KC_OP_SET: {
        if (len < 13 || req[1] >= ZMK_KEYMAP_LAYERS_LEN || req[2] >= ZMK_KEYMAP_LEN) {
            st = KC_ERR_ARGS;
            break;
        }
        if (atomic_get(&busy)) {
            st = KC_ERR_BUSY;
            break;
        }
        uint16_t id = sys_get_le16(req + 3);
        const char *name = zmk_behavior_find_behavior_name_from_local_id(id);
        if (!name) {
            st = KC_ERR_BEHAVIOR;
            break;
        }
        struct zmk_behavior_binding b = {
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_LOCAL_IDS_IN_BINDINGS)
            .local_id = id,
#endif
            .behavior_dev = name,
            .param1 = sys_get_le32(req + 5),
            .param2 = sys_get_le32(req + 9),
        };
        int ret = zmk_keymap_set_layer_binding_at_idx(req[1], req[2], b);
        if (ret < 0) {
            st = KC_ERR_KEYMAP;
        }
        break;
    }
    case KC_OP_SAVE:
    case KC_OP_DISCARD:
    case KC_OP_RESET:
        if (!atomic_cas(&busy, 0, 1)) {
            st = KC_ERR_BUSY;
            break;
        }
        pending_op = op;
        last_err = 0;
        k_work_submit(&kc_work);
        break;
    case KC_OP_STATUS:
        *p++ = zmk_keymap_check_unsaved_changes() > 0
#if IS_ENABLED(CONFIG_KOBITOKEY_BALL)
               || kobitokey_ball_unsaved()
#endif
#if IS_ENABLED(CONFIG_KOBITOKEY_PREFS)
               || kobitokey_prefs_unsaved()
#endif
#if IS_ENABLED(CONFIG_KOBITOKEY_GESTUREPAD)
               || kobitokey_pad_unsaved()
#endif
#if IS_ENABLED(CONFIG_KOBITOKEY_COMBO)
               || kobitokey_combo_unsaved()
#endif
#if IS_ENABLED(CONFIG_ZMK_POINTING)
               || kobitokey_click_lock_unsaved()
#endif
               || kobitokey_hold_tap_term_unsaved()
            ;
        *p++ = atomic_get(&busy) ? 1 : 0;
        put_u16(&p, (uint16_t)last_err);
        break;
    case KC_OP_NAMES:
        for (int l = 0; l < ZMK_KEYMAP_LAYERS_LEN; l++) {
            const char *n = zmk_keymap_layer_name(l);
            size_t sl = n ? MIN(strlen(n), 24) : 0;
            if (p + sl + 1 > resp + KC_RESP_MAX) {
                break;
            }
            memcpy(p, n, sl);
            p += sl;
            *p++ = 0;
        }
        break;
#if IS_ENABLED(CONFIG_KOBITOKEY_BALL)
    case KC_OP_BALL:
        *p++ = KOBITOKEY_BALL_SIDES;
        for (int i = 0; i < KOBITOKEY_BALL_SIDES; i++) {
            const struct kobitokey_ball *b = kobitokey_ball_get(i);
            put_u16(&p, b->cpi);
            put_u16(&p, b->slow_speed);
            put_u16(&p, b->fast_speed);
            put_u16(&p, b->slow_gain);
            put_u16(&p, b->fast_gain);
            *p++ = b->accel;
            *p++ = b->exponent;
            *p++ = b->scroll_x;
            *p++ = b->scroll_y;
            *p++ = b->flags;
            *p++ = b->tick;
            *p++ = (uint8_t)kobitokey_ball_rotation_get(i);
        }
        break;
    case KC_OP_BALL_SET: {
        if (len < 2 + KC_BALL_BYTES || req[1] >= KOBITOKEY_BALL_SIDES) {
            st = KC_ERR_ARGS;
            break;
        }
        const uint8_t *q = req + 2;
        struct kobitokey_ball b = {
            .cpi = sys_get_le16(q),
            .slow_speed = sys_get_le16(q + 2),
            .fast_speed = sys_get_le16(q + 4),
            .slow_gain = sys_get_le16(q + 6),
            .fast_gain = sys_get_le16(q + 8),
            .accel = q[10],
            .exponent = q[11],
            .scroll_x = q[12],
            .scroll_y = q[13],
            .flags = q[14],
            .tick = q[15],
        };
        if (kobitokey_ball_set(req[1], &b) < 0) {
            st = KC_ERR_ARGS;
        } else if (len >= 2 + KC_BALL_BYTES + 1) {
            kobitokey_ball_rotation_set(req[1], (int8_t)q[16]);
        }
        break;
    }
    case KC_OP_LAYER_BALL: {
        if (len < 2 || req[1] >= kobitokey_ball_layers()) {
            st = KC_ERR_ARGS;
            break;
        }
        const uint8_t l = req[1];
        *p++ = l;
        *p++ = kobitokey_ball_layers();
        for (int side = 0; side < KOBITOKEY_BALL_SIDES; side++) {
            struct kobitokey_ball_layer_side r;
            kobitokey_ball_layer_side_read(l, side, &r);
            *p++ = r.mode;
            *p++ = r.ov;
            put_u16(&p, r.cpi);
            *p++ = r.accel;
            *p++ = r.straight;
            *p++ = r.scroll_x;
            *p++ = r.scroll_y;
            *p++ = r.tick;
            for (int k = 0; k < 4; k++) {
                put_u16(&p, r.keys[k].local_id);
                put_u32(&p, r.keys[k].param1);
                put_u32(&p, r.keys[k].param2);
            }
        }
        const struct kobitokey_ball_layer *bl = kobitokey_ball_layer_get(l);
        *p++ = bl->led;
        *p++ = bl->haptic_off;
        break;
    }
    case KC_OP_LAYER_BALL_SET: {
        if (len < 3 + KC_LAYER_REC || req[1] >= kobitokey_ball_layers() ||
            req[2] >= KOBITOKEY_BALL_SIDES) {
            st = KC_ERR_ARGS;
            break;
        }
        const uint8_t *q = req + 3;
        struct kobitokey_ball_layer_side r = {
            .mode = q[0],
            .ov = q[1],
            .cpi = sys_get_le16(q + 2),
            .accel = q[4],
            .straight = q[5],
            .scroll_x = q[6],
            .scroll_y = q[7],
            .tick = q[8],
        };
        for (int k = 0; k < 4; k++) {
            const uint8_t *e = q + 9 + k * 10;
            r.keys[k].local_id = sys_get_le16(e);
            r.keys[k].param1 = sys_get_le32(e + 2);
            r.keys[k].param2 = sys_get_le32(e + 6);
        }
        if (kobitokey_ball_layer_side_set(req[1], req[2], &r) < 0) {
            st = KC_ERR_ARGS;
        }
        break;
    }
    case KC_OP_LAYER_MISC_SET:
        if (len < 4 || kobitokey_ball_layer_misc_set(req[1], req[2], req[3]) < 0) {
            st = KC_ERR_ARGS;
        }
        break;
    case KC_OP_GLOBAL: {
        const struct kobitokey_ball_global *g = kobitokey_ball_global_get();
        *p++ = (uint8_t)g->auto_layer;
        put_u16(&p, g->auto_ms);
        *p++ = g->haptic_scroll;
        break;
    }
    case KC_OP_GLOBAL_SET: {
        if (len < 5) {
            st = KC_ERR_ARGS;
            break;
        }
        struct kobitokey_ball_global g = {
            .auto_layer = (int8_t)req[1],
            .auto_ms = sys_get_le16(req + 2),
            .haptic_scroll = req[4],
        };
        kobitokey_ball_global_set(&g);
#if IS_ENABLED(CONFIG_KOBITOKEY_PREFS)
        kobitokey_prefs_sync_peer(); /* the scroll buzz switch covers the left ball too */
#endif
        break;
    }
#endif
    case KC_OP_LAYER_NAME_SET:
        if (len < 3 || req[1] >= ZMK_KEYMAP_LAYERS_LEN || len < 3 + req[2]) {
            st = KC_ERR_ARGS;
            break;
        }
        if (zmk_keymap_set_layer_name(req[1], (const char *)req + 3, req[2]) < 0) {
            st = KC_ERR_KEYMAP;
        }
        break;
#if IS_ENABLED(CONFIG_KOBITOKEY_PREFS)
    case KC_OP_PREFS:
        kobitokey_prefs_to_wire(kobitokey_prefs(), p);
        p += KOBITOKEY_PREFS_WIRE;
        break;
    case KC_OP_PREFS_SET: {
        if (len < 1 + KOBITOKEY_PREFS_WIRE) {
            st = KC_ERR_ARGS;
            break;
        }
        struct kobitokey_prefs np;
        kobitokey_prefs_from_wire(req + 1, &np);
        if (kobitokey_prefs_set(&np) < 0) {
            st = KC_ERR_ARGS;
        }
        kobitokey_prefs_sync_peer();
        break;
    }
#endif
#if IS_ENABLED(CONFIG_KOBITOKEY_GESTUREPAD)
    case KC_OP_PAD: {
        if (len < 2) {
            st = KC_ERR_ARGS;
            break;
        }
        *p++ = req[1];
        int n = kobitokey_pad_read(req[1], p, resp + KC_RESP_MAX - p);
        if (n < 0) {
            st = KC_ERR_ARGS;
            break;
        }
        p += n;
        break;
    }
    case KC_OP_PAD_SET:
        if (len < 2 || kobitokey_pad_write(req[1], req + 2, len - 2) < 0) {
            st = KC_ERR_ARGS;
        }
        break;
    case KC_OP_PAD_ZONE_SET:
        if (len < 3 || kobitokey_pad_zone_write(req[1], req[2], req + 3, len - 3) < 0) {
            st = KC_ERR_ARGS;
        }
        break;
    case KC_OP_PAD_LAYER: {
        if (len < 2) {
            st = KC_ERR_ARGS;
            break;
        }
        *p++ = req[1];
        int n = kobitokey_pad_layer_read(req[1], p, resp + KC_RESP_MAX - p);
        if (n < 0) {
            st = KC_ERR_ARGS;
            break;
        }
        p += n;
        break;
    }
    case KC_OP_PAD_LAYER_ZONE_SET:
        if (len < 3 || kobitokey_pad_layer_zone_write(req[1], req[2], req + 3, len - 3) < 0) {
            st = KC_ERR_ARGS;
        }
        break;
    case KC_OP_PAD_LAYER_SET:
        if (len < 5 || kobitokey_pad_layer_write(req[1], req[2], req[3], req[4]) < 0) {
            st = KC_ERR_ARGS;
        }
        break;
#endif
#if IS_ENABLED(CONFIG_KOBITOKEY_COMBO)
    case KC_OP_COMBOS: {
        int n = kobitokey_combo_read(p, resp + KC_RESP_MAX - p);
        if (n < 0) {
            st = KC_ERR_ARGS;
            break;
        }
        p += n;
        break;
    }
    case KC_OP_COMBO_SET: {
        if (len < 2) {
            st = KC_ERR_ARGS;
            break;
        }
        int ret = kobitokey_combo_stage(req[1], req + 2, len - 2);
        if (ret < 0) {
            st = ret == -ENODEV ? KC_ERR_BEHAVIOR : KC_ERR_ARGS;
        }
        break;
    }
    case KC_OP_COMBO_COMMIT:
        if (len < 2 || atomic_get(&busy)) {
            st = len < 2 ? KC_ERR_ARGS : KC_ERR_BUSY;
            break;
        }
        if (kobitokey_combo_commit(req[1]) < 0) {
            st = KC_ERR_ARGS;
        }
        break;
#endif
    case KC_OP_LAYERS: {
        int n = layers_in_order();
        int used = 0;
        while (used < ZMK_KEYMAP_LAYERS_LEN &&
               zmk_keymap_layer_index_to_id(used) != ZMK_KEYMAP_LAYER_ID_INVAL) {
            used++;
        }
        *p++ = used;
        *p++ = ZMK_KEYMAP_LAYERS_LEN;
        *p++ = n >= 0;
        break;
    }
#if IS_ENABLED(CONFIG_ZMK_KEYMAP_LAYER_REORDERING)
    case KC_OP_LAYER_COUNT: {
        int n = layers_in_order();
        if (len < 2 || req[1] < 1 || req[1] > ZMK_KEYMAP_LAYERS_LEN || n < 0) {
            st = KC_ERR_ARGS;
            break;
        }
        if (atomic_get(&busy)) {
            st = KC_ERR_BUSY;
            break;
        }
        while (n > req[1]) {
            zmk_keymap_layer_deactivate(n - 1);
            zmk_keymap_remove_layer(n - 1);
            n--;
        }
        while (n < req[1]) {
            if (zmk_keymap_add_layer() != n) {
                st = KC_ERR_KEYMAP;
                break;
            }
            n++;
        }
        break;
    }
#endif
#if IS_ENABLED(CONFIG_KOBITOKEY_HAPTIC)
    case KC_OP_BUZZ: {
        if (len < 2 || req[1] == 0) {
            st = KC_ERR_ARGS;
            break;
        }
        const uint16_t gap = len >= 4 ? sys_get_le16(req + 2) : 0;
        /* 5バイト目 = 鳴らす手(bit0 右・bit1 左)。無ければ右だけ(前と同じ) */
        const uint8_t sides = len >= 5 ? req[4] : 1;
        if (sides & 1) {
            if (gap) {
                kobitokey_haptic_double(req[1], MIN(gap, 1270));
            } else {
                kobitokey_haptic_effect(req[1]);
            }
        }
        if (sides & 2) {
            buzz_left(req[1]);
        }
        break;
    }
#endif
#if IS_ENABLED(CONFIG_KOBITOKEY_WATCH)
    case KC_OP_WATCH:
        kobitokey_watch_set(len >= 2 && req[1]);
        *p++ = (uint8_t)kobitokey_watch_layer();
        break;
#endif
#if IS_ENABLED(CONFIG_ZMK_POINTING)
    case KC_OP_CLICK_LOCK:
        put_u16(&p, kobitokey_click_lock_ms());
        *p++ = kobitokey_click_lock_mask();
        break;
    case KC_OP_CLICK_LOCK_SET:
        if (len < 3 ||
            kobitokey_click_lock_set(sys_get_le16(req + 1),
                                     len >= 4 ? req[3] : kobitokey_click_lock_mask()) < 0) {
            st = KC_ERR_ARGS;
        }
        break;
#endif
    case KC_OP_HOLD_TAP_TERM:
        put_u16(&p, kobitokey_hold_tap_term_get());
        put_u16(&p, kobitokey_hold_tap_quick_get());
        break;
    case KC_OP_HOLD_TAP_TERM_SET: {
        uint16_t old_term = kobitokey_hold_tap_term_get();
        if (len < 3 || kobitokey_hold_tap_term_set(sys_get_le16(req + 1)) < 0) {
            st = KC_ERR_ARGS;
        } else if (len >= 5 && kobitokey_hold_tap_quick_set(sys_get_le16(req + 3)) < 0) {
            kobitokey_hold_tap_term_set(old_term); /* all or nothing */
            st = KC_ERR_ARGS;
        }
        break;
    }
    default:
        st = KC_ERR_UNKNOWN_OP;
    }

    resp[0] = op;
    resp[1] = st;
    resp_len = st == KC_OK ? (p - resp) : 2;
}

/* The USB way in (kobitokey_connect_usb.c) hands over a whole request and
 * gets the answer copied out. Returns the answer's length. */
K_MUTEX_DEFINE(kc_lock);

uint16_t kobitokey_connect_handle(const uint8_t *req, uint16_t len, uint8_t *out, uint16_t out_max) {
    k_mutex_lock(&kc_lock, K_FOREVER);
    handle(req, len);
    uint16_t n = MIN(resp_len, out_max);
    memcpy(out, resp, n);
    k_mutex_unlock(&kc_lock);
    return n;
}

static bool ble_ev_on; /* ページが知らせを頼んでいる */

static void ev_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value) {
    ARG_UNUSED(attr);
    ble_ev_on = value == BT_GATT_CCC_NOTIFY;
}

static ssize_t rpc_read(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                        uint16_t len, uint16_t offset) {
    return bt_gatt_attr_read(conn, attr, buf, len, offset, resp, resp_len);
}

static ssize_t rpc_write(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf,
                         uint16_t len, uint16_t offset, uint8_t flags) {
    if (offset != 0) {
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
    }
    if (len < 1) {
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
    }
    k_mutex_lock(&kc_lock, K_FOREVER);
    handle(buf, len);
    k_mutex_unlock(&kc_lock);
    return len;
}

BT_GATT_SERVICE_DEFINE(kobitokey_connect_svc, BT_GATT_PRIMARY_SERVICE(BT_UUID_DECLARE_128(KC_SVC_UUID)),
                       BT_GATT_CHARACTERISTIC(BT_UUID_DECLARE_128(KC_RPC_UUID),
                                              BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE |
                                                  BT_GATT_CHRC_NOTIFY,
                                              BT_GATT_PERM_READ_ENCRYPT |
                                                  BT_GATT_PERM_WRITE_ENCRYPT,
                                              rpc_read, rpc_write, NULL),
                       BT_GATT_CCC(ev_ccc_changed,
                                   BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT));

/*
 * 動作確認の知らせを Bluetooth でも送る(kobitokey_watch.c が USB と同じ箱を渡してくる)。
 *
 * 前は USB だけで、Bluetooth でつないだページでは動作確認が効かなかった。返事と同じ口に
 * 「知らせ」を足し、ページが知らせを頼んだ(CCC を書いた)つながりにだけ送る。
 * 知らせはキーやボールの処理の中から来るので、そこでは列に積むだけにして、送るのは
 * システムのワークキューで。Bluetooth が詰まっても、キーやボールを待たせない。
 */
#define BLE_EV_MAX 7
K_MSGQ_DEFINE(ble_ev_q, BLE_EV_MAX + 1, 16, 1);

static void ble_ev_work_fn(struct k_work *work) {
    ARG_UNUSED(work);
    uint8_t f[BLE_EV_MAX + 1];
    while (k_msgq_get(&ble_ev_q, f, K_NO_WAIT) == 0) {
        (void)bt_gatt_notify(NULL, &kobitokey_connect_svc.attrs[2], f + 1, f[0]);
    }
}
static K_WORK_DEFINE(ble_ev_work, ble_ev_work_fn);

void kobitokey_connect_ble_event(const uint8_t *b, uint16_t n) {
    if (!ble_ev_on || n == 0 || n > BLE_EV_MAX) {
        return;
    }
    uint8_t f[BLE_EV_MAX + 1] = {(uint8_t)n};
    memcpy(f + 1, b, n);
    if (k_msgq_put(&ble_ev_q, f, K_NO_WAIT) == 0) { /* 入りきらないときは捨てる */
        k_work_submit(&ble_ev_work);
    }
}
