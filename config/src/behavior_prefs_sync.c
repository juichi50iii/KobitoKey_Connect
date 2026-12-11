/*
 * 振動・LED の設定(kobitokey_prefs)とパッドの区画を、右手から左手へ渡す
 * ための behavior。キーには割り当てない。ページがつながるのは右手だけで、
 * 左右の間には「向こうの behavior を名前で呼ぶ」口しか無いので、この形に
 * してある(behavior_haptic_tick.c と同じ理由)。
 *
 * 1種類 22 バイトを3回に分ける。1回に 8 バイト(param1 の上3バイト・param2・
 * 位置の1バイト)。位置は Bluetooth の分割リンクでは1バイトしか届かない
 * (zmk_split_run_behavior_data の position が uint8_t)。V124 までは4バイト
 * 詰めていて、残りの3バイトが左手で 0 になっていた。
 * param1 の下1バイト: bit0-1 何回目(0〜2)、bit2 KEEP、bit3 DEFAULTS、bit4-5 種類。
 */

#define DT_DRV_COMPAT kobitokey_behavior_prefs_sync

#include <string.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/logging/log.h>

#include <drivers/behavior.h>
#include <zmk/behavior.h>

#include <kobitokey_peer.h>
#include <kobitokey_watch.h>
#include <zephyr/sys/atomic.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define PEER_PART 8
#define PEER_PARTS 3
BUILD_ASSERT(PEER_PART * PEER_PARTS >= KC_PEER_BYTES, "the parts must hold a whole kind");
#define PEER_HEAD(kind, part, flags) ((uint8_t)((part) | ((flags) << 1) | ((kind) & 3) << 4))
#define PEER_PART_OF(h) ((h) & 3)
#define PEER_FLAGS(h) (((h) >> 1) & (KC_PEER_KEEP | KC_PEER_DEFAULTS))
#define PEER_KIND(h) (((h) >> 4) & 3)

#if IS_ENABLED(CONFIG_ZMK_SPLIT) && IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)

#include <zmk/split/central.h>

static void peer_call(uint8_t head, const uint8_t *b) {
    struct zmk_behavior_binding binding = {
        .behavior_dev = "kcprefs",
        .param1 = head | (uint32_t)b[0] << 8 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 24,
        .param2 = sys_get_le32(b + 3),
    };
    for (int src = 0; src < ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT; src++) {
        struct zmk_behavior_binding_event ev = {
            .position = b[7],
            .timestamp = k_uptime_get(),
            .source = src,
        };
        int err = zmk_split_central_invoke_behavior(src, &binding, ev, true);
        if (err) {
            LOG_WRN("settings to the other half: %d", err);
        }
    }
}

/*
 * 1回ずつ間を空けて送る。続けて6回送ると、左手で1種類まるごと届かないことが
 * あった(V125、左手のパッドの振動が直らない)。種類ごとに「次に送る中身」を
 * 1つだけ持ち、送っている途中に新しいのが来たら、その次に送る。
 */
#define PEER_GAP_MS 40

static struct {
    bool want;
    uint8_t flags;
    uint8_t w[PEER_PART * PEER_PARTS];
} peer_pend[KC_PEER_KINDS];
static int peer_cur_kind = -1, peer_cur_part;
static uint8_t peer_cur_flags, peer_cur_w[PEER_PART * PEER_PARTS];
static K_MUTEX_DEFINE(peer_lock);

static void peer_tx_fn(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(peer_tx, peer_tx_fn);

static void peer_tx_fn(struct k_work *work) {
    if (peer_cur_kind < 0) {
        k_mutex_lock(&peer_lock, K_FOREVER);
        for (int k = 0; k < KC_PEER_KINDS; k++) {
            if (peer_pend[k].want) {
                peer_pend[k].want = false;
                peer_cur_kind = k;
                peer_cur_part = 0;
                peer_cur_flags = peer_pend[k].flags;
                memcpy(peer_cur_w, peer_pend[k].w, sizeof(peer_cur_w));
                break;
            }
        }
        k_mutex_unlock(&peer_lock);
        if (peer_cur_kind < 0) {
            return;
        }
    }
    if (peer_cur_flags & KC_PEER_DEFAULTS) {
        static const uint8_t zero[PEER_PART];
        peer_call(PEER_HEAD(peer_cur_kind, PEER_PARTS - 1, peer_cur_flags), zero);
        peer_cur_kind = -1;
    } else {
        const int p = peer_cur_part++;
        peer_call(PEER_HEAD(peer_cur_kind, p, p == PEER_PARTS - 1 ? peer_cur_flags : 0),
                  peer_cur_w + p * PEER_PART);
        if (peer_cur_part >= PEER_PARTS) {
            peer_cur_kind = -1;
        }
    }
    k_work_schedule(&peer_tx, K_MSEC(PEER_GAP_MS));
}

/*
 * V170: 左手のパッドの電極の見張りを頼む/止める。設定の箱とは別の、1回きりの呼び出し
 * (頭の「何回目」を使われていない 3 にする。中身の1バイト目が 1 頼む / 0 止める)。
 * ページは2秒ごとに頼み直すので、頼むほうは1.5秒に1回まで(左手は5秒続く)。
 */
#define PEER_WATCH_PART 3
#define PEER_WATCH_GAP_MS 1500
static atomic_t peer_watch_want;
static uint32_t peer_watch_last;
static bool peer_watch_on;

static void peer_watch_fn(struct k_work *work) {
    const bool on = atomic_get(&peer_watch_want) != 0;
    const uint32_t now = k_uptime_get_32();
    if (on && peer_watch_on && now - peer_watch_last < PEER_WATCH_GAP_MS) {
        return;
    }
    if (!on && !peer_watch_on) {
        return;
    }
    peer_watch_on = on;
    peer_watch_last = now;
    const uint8_t b[PEER_PART] = {on ? 1 : 0};
    peer_call(PEER_HEAD(0, PEER_WATCH_PART, 0), b);
}
static K_WORK_DEFINE(peer_watch_work, peer_watch_fn);

void kobitokey_peer_watch(bool on) {
    atomic_set(&peer_watch_want, on ? 1 : 0);
    k_work_submit(&peer_watch_work);
}

void kobitokey_peer_send(uint8_t kind, uint8_t flags, const uint8_t *buf) {
    if (kind >= KC_PEER_KINDS) {
        return;
    }
    k_mutex_lock(&peer_lock, K_FOREVER);
    peer_pend[kind].want = true;
    peer_pend[kind].flags = flags;
    memset(peer_pend[kind].w, 0, sizeof(peer_pend[kind].w));
    memcpy(peer_pend[kind].w, buf, KC_PEER_BYTES);
    k_mutex_unlock(&peer_lock);
    k_work_schedule(&peer_tx, K_NO_WAIT);
}

#else

void kobitokey_peer_send(uint8_t kind, uint8_t flags, const uint8_t *buf) {}

#endif

#if IS_ENABLED(CONFIG_ZMK_SPLIT) && !IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)

__weak void kobitokey_prefs_peer_in(uint8_t flags, const uint8_t *buf) {}
__weak void kobitokey_pad_peer_in(uint8_t flags, const uint8_t *buf) {}
__weak void kobitokey_pad_layer_peer_in(uint8_t flags, const uint8_t *buf) {}

static uint8_t peer_buf[KC_PEER_KINDS][PEER_PART * PEER_PARTS];
static uint8_t peer_got[KC_PEER_KINDS]; /* 届いた回の印 */

__weak void kobitokey_pad_watch(bool on) {}

static void peer_in(uint32_t param1, uint32_t param2, uint32_t position) {
    const uint8_t head = param1 & 0xff, kind = PEER_KIND(head), part = PEER_PART_OF(head);
    if (part == 3) { /* V170: パッドの電極の見張り(右手の kobitokey_peer_watch) */
        kobitokey_pad_watch(((param1 >> 8) & 1) != 0);
        return;
    }
    if (kind >= KC_PEER_KINDS || part >= PEER_PARTS) {
        return;
    }
    void (*in)(uint8_t, const uint8_t *) = kind == KC_PEER_PADL  ? kobitokey_pad_layer_peer_in
                                           : kind == KC_PEER_PAD ? kobitokey_pad_peer_in
                                                                 : kobitokey_prefs_peer_in;
    const uint8_t flags = PEER_FLAGS(head);
    if (flags & KC_PEER_DEFAULTS) {
        peer_got[kind] = 0;
        in(flags, NULL);
        return;
    }
    if (part == 0) {
        peer_got[kind] = 0;
    }
    uint8_t *b = peer_buf[kind] + part * PEER_PART;
    b[0] = param1 >> 8;
    b[1] = param1 >> 16;
    b[2] = param1 >> 24;
    sys_put_le32(param2, b + 3);
    b[7] = position;
    peer_got[kind] |= BIT(part);
    if (part == PEER_PARTS - 1) {
        const bool whole = peer_got[kind] == BIT_MASK(PEER_PARTS);
        peer_got[kind] = 0;
        if (whole) {
            in(flags, peer_buf[kind]);
        }
    }
}

#endif

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

static int on_pressed(struct zmk_behavior_binding *binding, struct zmk_behavior_binding_event event) {
#if IS_ENABLED(CONFIG_ZMK_SPLIT) && !IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
    peer_in(binding->param1, binding->param2, event.position);
#endif
    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_released(struct zmk_behavior_binding *binding, struct zmk_behavior_binding_event event) {
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api prefs_sync_api = {
    .binding_pressed = on_pressed,
    .binding_released = on_released,
};

BEHAVIOR_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
                        &prefs_sync_api);

#endif
