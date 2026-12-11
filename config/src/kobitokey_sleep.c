/*
 * V152: 触らないと眠る(スリープのタイマー)。
 *
 * 眠るまでの分はページで変えられる(kobitokey_prefs の sleep_min。0 = 眠らない)。右手が
 * 左手へも同じ値を渡すので、左右それぞれが自分の触られ方で数えて眠る。
 *
 * V287(ユーザー「スリープから立ち上がるのが遅い」→ 二段の眠りに「1でいいよ！切りたい時は、
 * 電源切るから！」): V152 より前のファームは CONFIG_ZMK_SLEEP が無く、30 秒触らないと
 * ZMK の IDLE(Bluetooth はつないだまま、ボールのセンサーは自分の休みに入るだけ)になる
 * だけだった。だからキーもボールもすぐ効いた。V152 でここの System OFF を入れ、初期値
 * 15 分で眠るようにしたので、起こすたびに起動し直し + Mac とつなぎ直し(1〜3 秒)になった。
 * そこで:
 *   - 浅い眠り = 前と同じ IDLE。何も止めない(センサーを止めるとボールで起きられず、
 *     センサーはもともと自分で休むので、止めても減る電気はわずか)。
 *   - 深い眠り = この System OFF。初期値を 3 時間にし、時間の単位も足した
 *     (sleep_min が 121〜125 なら 3・4・6・8・12 時間)。切りたいときはユーザーが電源を切る。
 *
 * ZMK の眠り(CONFIG_ZMK_SLEEP)は時間がビルドで決まってしまうので、ZMK の方は
 * CONFIG_ZMK_IDLE_SLEEP_TIMEOUT をほぼ無限にして使わず、ここで数える:
 *   - ZMK が「しばらく触っていない」(IDLE、CONFIG_ZMK_IDLE_TIMEOUT 後)にしたら、残りを予約する。
 *   - 触ったら(ACTIVE)取り消す。
 *   - パッドやページのやり取りは ZMK が数えないので、kobitokey_sleep_kick() で延ばす。
 *   - USB につないでいる間は眠らない(ZMK と同じ)。
 *
 * 眠り方は ZMK と同じ(機器を止めて System OFF)。起きるのはキーだけ: キーの読み取り
 * (kscan0、wakeup-source)はそのまま残り、ボールのセンサーは止まるので転がしても起きない。
 * 起きると最初から起動し直す(押したキーは打たれない)。そのとき起動の振動を鳴らさないよう、
 * 眠る直前に GPREGRET2 の bit7 に印を残す(bit0〜6 は kobitokey_fold.c が使っている)。
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/led.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/poweroff.h>
#include <zephyr/sys/util.h>

#include <hal/nrf_power.h>

#include <zmk/activity.h>
#include <zmk/event_manager.h>
#include <zmk/events/activity_state_changed.h>
#include <zmk/pm.h>

#include <kobitokey_prefs.h>
#include <kobitokey_sleep.h>
#if IS_ENABLED(CONFIG_KOBITOKEY_HAPTIC)
#include <kobitokey_haptic.h>
#endif
#if IS_ENABLED(CONFIG_KOBITOKEY_VBUS_SENSE)
#include <kobitokey_vbus.h>
#elif IS_ENABLED(CONFIG_USB_DEVICE_STACK)
#include <zmk/usb.h>
#endif

LOG_MODULE_REGISTER(kobitokey_sleep, CONFIG_ZMK_LOG_LEVEL);

/* 起動し直したことを覚えておく所(System OFF をまたいで残る) */
#define SLEEP_REG 1U /* GPREGRET2 */
#define SLEEP_FLAG BIT(7)
/* UF2 ブートローダーに「わざと眠って起きた」と伝え、DFU の確認を飛ばして ZMK へ進ませる(kobitokey_fold.c と同じ) */
#define BOOTLOADER_REG 0U
#define BOOTLOADER_SKIP 0x6DU

static bool woke;

bool kobitokey_sleep_woke(void) { return woke; }

/* ほかの何より先に印を読んで消す(kobitokey_fold.c の早い処理が GPREGRET2 を書き直す前に) */
static int sleep_early_init(void) {
    const uint8_t r = (uint8_t)nrf_power_gpregret_get(NRF_POWER, SLEEP_REG);
    woke = (r & SLEEP_FLAG) != 0;
    if (woke) {
        nrf_power_gpregret_set(NRF_POWER, SLEEP_REG, r & ~SLEEP_FLAG);
    }
    return 0;
}
SYS_INIT(sleep_early_init, EARLY, 0);

static bool usb_powered(void) {
#if IS_ENABLED(CONFIG_KOBITOKEY_VBUS_SENSE)
    return kobitokey_vbus_is_connected();
#elif IS_ENABLED(CONFIG_USB_DEVICE_STACK)
    return zmk_usb_is_powered();
#else
    return false;
#endif
}

static void leds_off(void) {
#if DT_HAS_COMPAT_STATUS_OKAY(gpio_leds)
    /* LED の線の状態は System OFF の間も残るので、消してから眠る */
    const struct device *const led_dev = DEVICE_DT_GET(DT_COMPAT_GET_ANY_STATUS_OKAY(gpio_leds));
    if (device_is_ready(led_dev)) {
        led_off(led_dev, DT_NODE_CHILD_IDX(DT_ALIAS(led_red)));
        led_off(led_dev, DT_NODE_CHILD_IDX(DT_ALIAS(led_green)));
        led_off(led_dev, DT_NODE_CHILD_IDX(DT_ALIAS(led_blue)));
    }
#endif
}

static void go_to_sleep(uint8_t min) {
    LOG_INF("untouched for %u min: going to sleep (a key wakes it)", min);

#if IS_ENABLED(CONFIG_KOBITOKEY_HAPTIC)
    /* モーターを動かしたまま眠らない */
    kobitokey_haptic_shutdown();
#endif
    leds_off();

    /* ボールのセンサーなど、止められる機器を止める。キーの読み取り(wakeup-source)は残る */
    if (zmk_pm_suspend_devices() < 0) {
        LOG_ERR("could not stop the devices; staying awake");
        zmk_pm_resume_devices();
        return;
    }

    nrf_power_gpregret_set(NRF_POWER, SLEEP_REG,
                           nrf_power_gpregret_get(NRF_POWER, SLEEP_REG) | SLEEP_FLAG);
    nrf_power_gpregret_set(NRF_POWER, BOOTLOADER_REG, BOOTLOADER_SKIP);

    sys_poweroff();
}

/* V287: sleep_min の値 → 分。120 までは分のまま、121〜125 は時間 */
static uint32_t kobitokey_sleep_minutes(uint8_t code) {
    static const uint16_t hours[] = {3, 4, 6, 8, 12};
    if (code > 120 && code <= KOBITOKEY_SLEEP_CODE_MAX) {
        return hours[code - 121] * 60U;
    }
    return code;
}

/* 最後に使っていたと分かっている時刻(k_uptime_get) */
static int64_t last_touch;

static void sleep_check(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(sleep_work, sleep_check);

static void sleep_check(struct k_work *work) {
    ARG_UNUSED(work);
    if (zmk_activity_get_state() != ZMK_ACTIVITY_IDLE) {
        return;
    }
    const uint8_t min = kobitokey_prefs()->sleep_min;
    if (min == 0) {
        return; /* 眠らない。分が変わったら、変えたときの kick でまた見に来る */
    }
    const int64_t now = k_uptime_get(),
                  due = last_touch + (int64_t)kobitokey_sleep_minutes(min) * 60 * 1000;
    if (now < due) {
        k_work_reschedule(&sleep_work, K_MSEC(due - now));
        return;
    }
    if (usb_powered()) {
        /* USB の間は眠らない。抜いたあとに眠れるよう、ときどき見直す */
        k_work_reschedule(&sleep_work, K_SECONDS(60));
        return;
    }
    go_to_sleep(min);
}

void kobitokey_sleep_kick(void) {
    last_touch = k_uptime_get();
    if (zmk_activity_get_state() == ZMK_ACTIVITY_IDLE) {
        k_work_reschedule(&sleep_work, K_SECONDS(1));
    }
}

static int sleep_listener(const zmk_event_t *eh) {
    const struct zmk_activity_state_changed *ev = as_zmk_activity_state_changed(eh);
    if (ev == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }
    if (ev->state == ZMK_ACTIVITY_IDLE) {
        /* ZMK は最後に触ってから CONFIG_ZMK_IDLE_TIMEOUT 後に IDLE にする */
        const int64_t t = k_uptime_get() - CONFIG_ZMK_IDLE_TIMEOUT;
        if (t > last_touch) {
            last_touch = t;
        }
        k_work_reschedule(&sleep_work, K_NO_WAIT);
    } else if (ev->state == ZMK_ACTIVITY_ACTIVE) {
        k_work_cancel_delayable(&sleep_work);
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(kobitokey_sleep, sleep_listener);
ZMK_SUBSCRIPTION(kobitokey_sleep, zmk_activity_state_changed);
