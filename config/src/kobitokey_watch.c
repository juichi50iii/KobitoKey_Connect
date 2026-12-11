/*
 * 動作確認の「見張り」。
 *
 * 設定ページの試し打ち(動作確認)は、ブラウザに届いたキーから場所を推測していた。それだと
 * 届かないキー(接続の切り替え・&none・MO だけ・パッド)は確かめられず、左右に同じキーが
 * あるとどちらか分からず、ほかのマウスを動かしてもボールが緑になる。
 *
 * そこで、ページが見張りを頼んでいる間だけ(KC_OP_WATCH、5秒ごとに頼み直す。止まったら
 * 5秒で終わる)、キーボード自身が USB で知らせる。返事とは別の、頼まれていない箱:
 *
 *     [0xF0][1][位置][押した 1 / 離した 0]   キー。パッドの合図(左手のパッドの位置 40〜)も
 *     [0xF0][2][ボール 0 右 / 1 左]          ボールが動いた(1つのボールにつき 0.12 秒に1回まで)
 *     [0xF0][3][パッド 0 右]                 右手(親機)のパッドが何かを送った
 *     [0xF0][4][レイヤー]                    いちばん上で効いているレイヤーが変わった
 *     [0xF0][5][パッド 0 右 / 1 左][下位][上位]  パッドの電極(センサー16個)のうち触れているもの
 *                                            (ロックと関係なく。左手の分は位置 60〜75 で届く)
 *
 * キーの知らせは、同時押し(kobitokey_combo.c)やパッド(kobitokey_gesturepad.c)が位置の
 * イベントをつかむ前に拾う必要がある。なので app に積み、CMakeLists.txt でその2つより前に置く
 * (ZMK のリスナーはリンクされた順に呼ばれる)。
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>

#include <zmk/event_manager.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/keymap.h>

#include <kobitokey_watch.h>

#define WATCH_KEEP_MS 5000
#define BALL_GAP_MS 120
#define PAD_GAP_MS 120
#define EV_MARK 0xF0

void kobitokey_connect_usb_event(const uint8_t *b, uint16_t n);
void kobitokey_connect_ble_event(const uint8_t *b, uint16_t n);

/* 同じ知らせを USB と Bluetooth の両方へ。Bluetooth は、ページが知らせを頼んだつながりにだけ届く */
static void emit(const uint8_t *b, uint16_t n) {
    kobitokey_connect_usb_event(b, n);
    kobitokey_connect_ble_event(b, n);
}

static atomic_t until_ms; /* 見張りの終わる時刻(0 = 見張っていない) */

/* パッドの無い機種・左右の無い機種では何もしない(本物は kobitokey_gesturepad.c / behavior_prefs_sync.c) */
__weak void kobitokey_pad_watch(bool on) {}
__weak void kobitokey_peer_watch(bool on) {}

void kobitokey_watch_set(bool on) {
    atomic_set(&until_ms, on ? (atomic_val_t)(k_uptime_get_32() + WATCH_KEEP_MS) : 0);
    kobitokey_pad_watch(on); /* 電極の見張りも一緒に(右手のパッド・左手のパッド) */
    kobitokey_peer_watch(on);
}

static bool watching(void) {
    const uint32_t u = (uint32_t)atomic_get(&until_ms);
    return u && (int32_t)(u - k_uptime_get_32()) > 0;
}

int kobitokey_watch_layer(void) { return zmk_keymap_highest_layer_active(); }

static void send3(uint8_t kind, uint8_t a, int b) {
    uint8_t f[4] = {EV_MARK, kind, a, (uint8_t)b};
    emit(f, b < 0 ? 3 : 4);
}

/* ----- キー ----- */

static uint16_t pad_mask[2];

void kobitokey_watch_pad_mask(int side, uint16_t mask) {
    if (side < 0 || side > 1) {
        return;
    }
    pad_mask[side] = mask;
    if (watching()) {
        uint8_t f[5] = {EV_MARK, 5, (uint8_t)side, (uint8_t)mask, (uint8_t)(mask >> 8)};
        emit(f, sizeof(f));
    }
}

static int watch_key_listener(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);
    if (!ev) {
        return ZMK_EV_EVENT_BUBBLE;
    }
    /* 左手のパッドの電極(位置 60〜75)。キーとしては知らせない(右手の gesturepad_left が飲み込む) */
    if (ev->source != ZMK_POSITION_STATE_CHANGE_SOURCE_LOCAL &&
        ev->position >= KOBITOKEY_PAD_WATCH_FIRST_POSITION &&
        ev->position < KOBITOKEY_PAD_WATCH_FIRST_POSITION + KOBITOKEY_PAD_WATCH_SENSORS) {
        const uint16_t bit = BIT(ev->position - KOBITOKEY_PAD_WATCH_FIRST_POSITION);
        kobitokey_watch_pad_mask(1, ev->state ? (pad_mask[1] | bit) : (pad_mask[1] & ~bit));
        return ZMK_EV_EVENT_BUBBLE;
    }
    if (watching()) {
        send3(1, (uint8_t)ev->position, ev->state ? 1 : 0);
    }
    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(kc_watch_key, watch_key_listener);
ZMK_SUBSCRIPTION(kc_watch_key, zmk_position_state_changed);

/* ----- レイヤー ----- */

static int watch_layer_listener(const zmk_event_t *eh) {
    if (watching()) {
        send3(4, (uint8_t)zmk_keymap_highest_layer_active(), -1);
    }
    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(kc_watch_layer, watch_layer_listener);
ZMK_SUBSCRIPTION(kc_watch_layer, zmk_layer_state_changed);

/* ----- ボール(kc_ball の向きの補正と同じ、chosen の入力の機器) ----- */

static uint32_t ball_last[2];

static void ball_moved(int side, struct input_event *evt) {
    if (evt->type != INPUT_EV_REL || (evt->code != INPUT_REL_X && evt->code != INPUT_REL_Y) ||
        evt->value == 0 || !watching()) {
        return;
    }
    const uint32_t now = k_uptime_get_32();
    if (ball_last[side] && now - ball_last[side] < BALL_GAP_MS) {
        return;
    }
    ball_last[side] = now;
    send3(2, (uint8_t)side, -1);
}

#if DT_HAS_CHOSEN(kobitokey_ball_right)
static void ball_right_cb(struct input_event *evt) { ball_moved(0, evt); }
INPUT_CALLBACK_DEFINE(DEVICE_DT_GET(DT_CHOSEN(kobitokey_ball_right)), ball_right_cb);
#endif
#if DT_HAS_CHOSEN(kobitokey_ball_left)
static void ball_left_cb(struct input_event *evt) { ball_moved(1, evt); }
INPUT_CALLBACK_DEFINE(DEVICE_DT_GET(DT_CHOSEN(kobitokey_ball_left)), ball_left_cb);
#endif

/* ----- 親機のパッド(kobitokey_gesturepad.c が送るたびに呼ぶ) ----- */

static uint32_t pad_last;

void kobitokey_watch_pad(int side) {
    if (!watching()) {
        return;
    }
    const uint32_t now = k_uptime_get_32();
    if (pad_last && now - pad_last < PAD_GAP_MS) {
        return;
    }
    pad_last = now;
    send3(3, (uint8_t)side, -1);
}
