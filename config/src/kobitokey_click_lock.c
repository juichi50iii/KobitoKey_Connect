/*
 * V279 ドラッグロック(設定)。
 *
 * ボールでドラッグするとき、クリックを押さえたまま親指で転がし続けるのはつらい。
 * クリックを決まった時間より長く押すと、離しても押したままにする。次に同じボタンを
 * 押すと離れる(Windows の「クリックロック」と同じ考え)。
 *
 * ふつうのクリックや、短い長押しで押したままになると困るので、最初はオフ(0 ms)。
 * コビトコネクトのマウスの画面でオンにして、長さと効くボタンを決める。
 *
 * 置き場所: ZMK の &mkp はクリックを入力(INPUT_BTN_0〜)として mkp_input_listener に
 * 流す。その通り道に、この input processor を挟む(キーマップの &mkp_input_listener)。
 * 押したままにするには「離した」を握りつぶし、離すときは次の「押した」を握りつぶして
 * その「離した」を通す。マウスの報告は自前で作らない。
 *
 * 押したままになる時間に届いた瞬間、振動のある機種は長押しと同じ手ごたえを返す
 * (まだ指を離していないうちに、ロックされると分かるように)。
 *
 * V281(ユーザー「指定時間中に、他に動作が入らなかった時にだけ発動するようにできる？？」
 * スライダーをつかんで動かしているうちに時間が来てロックされ、意図せず動くのがうざい):
 * 待っている間にボールが動いた(左右どちらでも、スクロールも)、または他のキーを押したら、
 * その長押しではロックしない。時間が来てから(手ごたえのあと)動かすのはドラッグなので、そのまま。
 * ボールは指を置いただけのわずかな揺れで外れないよう、合わせて数カウントまでは見逃す。
 *
 * V282(ユーザー「CAD とかだと、中クリックや右クリックでもドラッグ的な動きするじゃん？？」):
 * 左・右・中のどれに効かせるかを選べる(ビット 0 左 / 1 右 / 2 中。最初は左だけ)。
 * ボタンごとに別々にロックし、離すのは同じボタンをもう一度押したとき。
 *
 * V292(長押しと同じく「ファイルが勝つ」): 最初の値をキーマップの節に書けるようにした
 * (lock-ms・buttons。書かなければ 0 = オフ・1 = 左だけ)。保存のときにその最初の値の指紋も
 * kcclk/fp に書き、起動時に今のファームと違えば(または指紋が無ければ)保存を捨てる。
 */

#define DT_DRV_COMPAT kobitokey_input_processor_click_lock

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/input/input.h>
#include <zephyr/settings/settings.h>
#include <zephyr/logging/log.h>
#include <drivers/input_processor.h>
#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>

#include <kobitokey_click_lock.h>
#if IS_ENABLED(CONFIG_KOBITOKEY_HAPTIC_HOLD_TICK)
#include "kobitokey_haptic.h"
#endif

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

/* ---------- 設定(ページから・保存) ---------- */

/* V292: 最初の値はキーマップの節(1つ目)から。節が無いビルドは 0 / 左だけ */
#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)
#define DEF_MS DT_INST_PROP_OR(0, lock_ms, 0)
#define DEF_MASK DT_INST_PROP_OR(0, buttons, KOBITOKEY_CLICK_LOCK_MASK_DEFAULT)
#else
#define DEF_MS 0
#define DEF_MASK KOBITOKEY_CLICK_LOCK_MASK_DEFAULT
#endif
BUILD_ASSERT(DEF_MS <= KOBITOKEY_CLICK_LOCK_MAX_MS, "lock-ms is too long");
BUILD_ASSERT(!(DEF_MASK & ~KOBITOKEY_CLICK_LOCK_MASK_ALL), "buttons: bit 0 left / 1 right / 2 middle");

static uint16_t live_ms = DEF_MS;    /* いま効いている長さ */
static uint16_t saved_ms = DEF_MS;   /* 保存してある長さ */
static uint8_t live_mask = DEF_MASK;
static uint8_t saved_mask = DEF_MASK;

static uint32_t fingerprint(void) {
    const uint8_t d[3] = {DEF_MS & 0xff, DEF_MS >> 8, DEF_MASK};
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < sizeof(d); i++) {
        h = (h ^ d[i]) * 16777619u;
    }
    return h;
}

uint16_t kobitokey_click_lock_ms(void) { return live_ms; }
uint8_t kobitokey_click_lock_mask(void) { return live_mask; }

int kobitokey_click_lock_set(uint16_t ms, uint8_t mask) {
    if (ms > KOBITOKEY_CLICK_LOCK_MAX_MS || (mask & ~KOBITOKEY_CLICK_LOCK_MASK_ALL)) {
        return -EINVAL;
    }
    live_ms = ms;
    live_mask = mask;
    return 0;
}

bool kobitokey_click_lock_unsaved(void) { return live_ms != saved_ms || live_mask != saved_mask; }

int kobitokey_click_lock_save(void) {
    uint32_t fp = fingerprint();
    int ret = settings_save_one("kcclk/v", &live_ms, sizeof(live_ms));
    if (ret >= 0) {
        ret = settings_save_one("kcclk/m", &live_mask, sizeof(live_mask));
    }
    if (ret >= 0) {
        ret = settings_save_one("kcclk/fp", &fp, sizeof(fp));
    }
    if (ret >= 0) {
        saved_ms = live_ms;
        saved_mask = live_mask;
    }
    return ret;
}

void kobitokey_click_lock_discard(void) {
    live_ms = saved_ms;
    live_mask = saved_mask;
}

int kobitokey_click_lock_reset(void) {
    live_ms = saved_ms = DEF_MS;
    live_mask = saved_mask = DEF_MASK;
    settings_delete("kcclk/m");
    settings_delete("kcclk/fp");
    return settings_delete("kcclk/v");
}

/* V292: 読んだ値は commit で指紋を確かめてから使う */
static uint16_t loaded_ms = DEF_MS;
static uint8_t loaded_mask = DEF_MASK;
static bool loaded_any;
static uint32_t loaded_fp;
static bool loaded_fp_found;

static int cb_set(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg) {
    if (settings_name_steq(name, "v", NULL)) {
        uint16_t v;
        if (len == sizeof(v) && read_cb(cb_arg, &v, sizeof(v)) == sizeof(v) &&
            v <= KOBITOKEY_CLICK_LOCK_MAX_MS) {
            loaded_ms = v;
            loaded_any = true;
        }
    } else if (settings_name_steq(name, "m", NULL)) {
        uint8_t m;
        if (len == sizeof(m) && read_cb(cb_arg, &m, sizeof(m)) == sizeof(m) &&
            !(m & ~KOBITOKEY_CLICK_LOCK_MASK_ALL)) {
            loaded_mask = m;
            loaded_any = true;
        }
    } else if (settings_name_steq(name, "fp", NULL)) {
        loaded_fp_found = len == sizeof(loaded_fp) &&
                          read_cb(cb_arg, &loaded_fp, sizeof(loaded_fp)) == sizeof(loaded_fp);
    }
    return 0;
}

static int cb_commit(void) {
    if (!loaded_any) {
        return 0;
    }
    loaded_any = false;
    if (loaded_fp_found && loaded_fp == fingerprint()) {
        live_ms = saved_ms = loaded_ms;
        live_mask = saved_mask = loaded_mask;
    } else {
        /* コードの最初の値が変わった(か、指紋の無い V279〜V291 の保存): ファイルの値を使う */
        LOG_INF("drag lock defaults changed in the firmware: dropping saved ones");
        settings_delete("kcclk/v");
        settings_delete("kcclk/m");
        settings_delete("kcclk/fp");
    }
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(kobitokey_click_lock, "kcclk", NULL, cb_set, cb_commit, NULL);

/* ---------- クリックの通り道 ---------- */

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

#define NBTN 3 /* INPUT_BTN_0 左 / 1 右 / 2 中(ZMK の MB1〜MB3) */

struct btn_state {
    bool armed;     /* 押している間に、長さに届いた(いま離すとロック) */
    bool locked;    /* 離しても押したままにしている */
    bool unlocking; /* ロック中の次の「押した」を握りつぶした。対の「離した」は通して離す */
    bool waiting;   /* 押していて、まだ時間が来ていない(この間に何か動いたら取りやめ) */
    int64_t wait_since;
    struct k_work_delayable arm_work;
};

static struct btn_state btns[NBTN];
static uint32_t wait_move; /* 待っている間のボールの動き(カウントの絶対値の合計) */

/* 指を置いただけの揺れは見逃す(センサーのカウント。CPI 600 で約 0.25mm) */
#define CLICK_LOCK_MOVE_SLOP 6
/* クリックのキーそのものの「押した」を、他のキーと取り違えないための間 */
#define CLICK_LOCK_KEY_GUARD_MS 30

static void arm_fn(struct k_work *work) {
    struct k_work_delayable *dw = k_work_delayable_from_work(work);
    struct btn_state *b = CONTAINER_OF(dw, struct btn_state, arm_work);
    if (!b->waiting) {
        return;
    }
    b->waiting = false;
    b->armed = true;
#if IS_ENABLED(CONFIG_KOBITOKEY_HAPTIC_HOLD_TICK)
    kobitokey_haptic_effect(CONFIG_KOBITOKEY_HAPTIC_HOLD_TICK_EFFECT);
#endif
}

static bool any_waiting(void) {
    for (int i = 0; i < NBTN; i++) {
        if (btns[i].waiting) {
            return true;
        }
    }
    return false;
}

static void give_up(void) {
    for (int i = 0; i < NBTN; i++) {
        if (btns[i].waiting) {
            btns[i].waiting = false;
            k_work_cancel_delayable(&btns[i].arm_work);
            LOG_DBG("drag lock %d: something moved while waiting", i);
        }
    }
}

/* ボール(左右・スクロール)の動きを見る。左手のボールも右手に届いた入力として見える */
static void click_lock_input_cb(struct input_event *event) {
    if (event->type != INPUT_EV_REL || event->value == 0 || !any_waiting()) {
        return;
    }
    if (event->code == INPUT_REL_WHEEL || event->code == INPUT_REL_HWHEEL) {
        give_up();
        return;
    }
    if (event->code == INPUT_REL_X || event->code == INPUT_REL_Y) {
        wait_move += (uint32_t)(event->value < 0 ? -event->value : event->value);
        if (wait_move > CLICK_LOCK_MOVE_SLOP) {
            give_up();
        }
    }
}
INPUT_CALLBACK_DEFINE(NULL, click_lock_input_cb);

/* 他のキーを押したら取りやめ(クリックのキー自身の「押した」は同時に来るので間で見分ける) */
static int click_lock_key_listener(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);
    if (!ev || !ev->state) {
        return ZMK_EV_EVENT_BUBBLE;
    }
    int64_t now = k_uptime_get();
    for (int i = 0; i < NBTN; i++) {
        struct btn_state *b = &btns[i];
        if (b->waiting && now - b->wait_since > CLICK_LOCK_KEY_GUARD_MS) {
            b->waiting = false;
            k_work_cancel_delayable(&b->arm_work);
        }
    }
    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(kobitokey_click_lock, click_lock_key_listener);
ZMK_SUBSCRIPTION(kobitokey_click_lock, zmk_position_state_changed);

static int click_lock_handle_event(const struct device *dev, struct input_event *event,
                                   uint32_t param1, uint32_t param2,
                                   struct zmk_input_processor_state *state) {
    ARG_UNUSED(dev);
    ARG_UNUSED(param1);
    ARG_UNUSED(param2);
    ARG_UNUSED(state);

    if (event->type != INPUT_EV_KEY || event->code < INPUT_BTN_0 ||
        event->code >= INPUT_BTN_0 + NBTN) {
        return ZMK_INPUT_PROC_CONTINUE;
    }
    int i = event->code - INPUT_BTN_0;
    struct btn_state *b = &btns[i];
    bool on = live_ms > 0 && (live_mask & BIT(i));

    if (event->value) { /* 押した */
        if (b->locked) {
            /* もう押したままなので、この「押した」は捨てる。対の「離した」で離す
             * (ページで切ったあとでも、残っているロックは外せるように on は見ない) */
            b->locked = false;
            b->unlocking = true;
            return ZMK_INPUT_PROC_STOP;
        }
        b->armed = false;
        if (on) {
            b->waiting = true;
            b->wait_since = k_uptime_get();
            wait_move = 0;
            k_work_reschedule(&b->arm_work, K_MSEC(live_ms));
        }
        return ZMK_INPUT_PROC_CONTINUE;
    }

    /* 離した */
    b->waiting = false;
    k_work_cancel_delayable(&b->arm_work);
    if (b->unlocking) {
        b->unlocking = false;
        return ZMK_INPUT_PROC_CONTINUE;
    }
    if (b->armed && on) {
        b->armed = false;
        b->locked = true;
        LOG_DBG("drag lock %d on", i);
        return ZMK_INPUT_PROC_STOP;
    }
    b->armed = false;
    return ZMK_INPUT_PROC_CONTINUE;
}

static int click_lock_init(const struct device *dev) {
    ARG_UNUSED(dev);
    for (int i = 0; i < NBTN; i++) {
        k_work_init_delayable(&btns[i].arm_work, arm_fn);
    }
    return 0;
}

static const struct zmk_input_processor_driver_api click_lock_api = {
    .handle_event = click_lock_handle_event,
};

#define CLICK_LOCK_INST(n)                                                                         \
    DEVICE_DT_INST_DEFINE(n, click_lock_init, NULL, NULL, NULL, POST_KERNEL,                       \
                          CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &click_lock_api);

DT_INST_FOREACH_STATUS_OKAY(CLICK_LOCK_INST)

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
