/*
 * V284(ユーザーが次の作業に「長押しの判定時間」を選んだ): 長押しを付けたキー(&mt・&lt・
 * Space の lt2_space_repeat など、ZMK の hold-tap 全部)の、タップと長押しの境目の時間を
 * コビトコネクトから変える。
 *
 * ZMK の hold-tap は devicetree の tapping-term-ms を const の設定に焼き込むので、
 * そのままでは変えられない。ZMK に小さいパッチ(patches/zmk-hold-tap-runtime-term.patch、
 * scripts/local-build.sh が当てる)を当て、判定に使う時間を下の kobitokey_hold_tap_term_ms
 * から読む。0 のときは devicetree の値(このファームはどれも 200ms)。
 * ZMK 側は弱い参照なので、パッチの無いビルドでも通る(そのときこの値は効かない)。
 *
 * V286(ユーザーが次に「連打の判定時間」を選んだ): quick-tap の時間も同じ道で変える。
 * タップしてからこの時間内に同じキーを押さえると、長押しにならずタップの連打になる。
 * 保存の値: 0 = devicetree の値(このファームは 200ms)、1 = 使わない、50〜1000 = ms。
 * ZMK に渡す kobitokey_hold_tap_quick_ms は 0 = devicetree、-1 = 使わない、他は ms。
 *
 * V292(ユーザー「よろ！」= 長押し・ドラッグロックにも指紋を): キー配置・ボールなどと同じく
 * 「ファイルが勝つ」。保存のときに、ファームの hold-tap 全部の tapping-term-ms と quick-tap-ms
 * から取った指紋(FNV-1a)も kcht/fp に書き、起動時に今のファームの指紋と違えば(または
 * 指紋が無ければ)保存してあった時間を捨てる。コードで時間を変えたファームを入れると
 * コードの値になり、同じファームを入れ直しただけならページの値が残る。
 */

#include <errno.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>

#include <kobitokey_hold_tap_term.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

/* V292: ファームの hold-tap の時間(指紋のもと)。プロパティが無いものは -1 */
#define HT_DEFAULTS(n) DT_PROP_OR(n, tapping_term_ms, -1), DT_PROP_OR(n, quick_tap_ms, -1),
static const int32_t ht_defaults[] = {DT_FOREACH_STATUS_OKAY(zmk_behavior_hold_tap, HT_DEFAULTS) 0};

static uint32_t fingerprint(void) {
    const uint8_t *b = (const uint8_t *)ht_defaults;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < sizeof(ht_defaults); i++) {
        h = (h ^ b[i]) * 16777619u;
    }
    return h;
}

/* ZMK の behavior_hold_tap.c(パッチ後)が読む。0 = devicetree の値 */
int kobitokey_hold_tap_term_ms;

/* ZMK が読む。0 = devicetree の値、-1 = 連打なし */
int kobitokey_hold_tap_quick_ms;

static uint16_t saved_ms;
static uint16_t live_quick, saved_quick; /* 保存の形(0 / 1 / ms) */

static bool quick_ok(uint16_t v) {
    return v == 0 || v == KOBITOKEY_HOLD_TAP_QUICK_OFF ||
           (v >= KOBITOKEY_HOLD_TAP_QUICK_MIN_MS && v <= KOBITOKEY_HOLD_TAP_QUICK_MAX_MS);
}
static void quick_apply(uint16_t v) {
    live_quick = v;
    kobitokey_hold_tap_quick_ms = v == KOBITOKEY_HOLD_TAP_QUICK_OFF ? -1 : (int)v;
}

uint16_t kobitokey_hold_tap_quick_get(void) { return live_quick; }

int kobitokey_hold_tap_quick_set(uint16_t v) {
    if (!quick_ok(v)) {
        return -EINVAL;
    }
    quick_apply(v);
    return 0;
}

uint16_t kobitokey_hold_tap_term_get(void) { return (uint16_t)kobitokey_hold_tap_term_ms; }

int kobitokey_hold_tap_term_set(uint16_t ms) {
    if (ms != 0 && (ms < KOBITOKEY_HOLD_TAP_TERM_MIN_MS || ms > KOBITOKEY_HOLD_TAP_TERM_MAX_MS)) {
        return -EINVAL;
    }
    kobitokey_hold_tap_term_ms = ms;
    return 0;
}

bool kobitokey_hold_tap_term_unsaved(void) {
    return kobitokey_hold_tap_term_ms != saved_ms || live_quick != saved_quick;
}

int kobitokey_hold_tap_term_save(void) {
    uint16_t v = (uint16_t)kobitokey_hold_tap_term_ms;
    uint32_t fp = fingerprint();
    int ret = settings_save_one("kcht/v", &v, sizeof(v));
    if (ret >= 0) {
        ret = settings_save_one("kcht/q", &live_quick, sizeof(live_quick));
    }
    if (ret >= 0) {
        ret = settings_save_one("kcht/fp", &fp, sizeof(fp));
    }
    if (ret >= 0) {
        saved_ms = v;
        saved_quick = live_quick;
    }
    return ret;
}

void kobitokey_hold_tap_term_discard(void) {
    kobitokey_hold_tap_term_ms = saved_ms;
    quick_apply(saved_quick);
}

int kobitokey_hold_tap_term_reset(void) {
    kobitokey_hold_tap_term_ms = saved_ms = 0;
    saved_quick = 0;
    quick_apply(0);
    settings_delete("kcht/q");
    settings_delete("kcht/fp");
    return settings_delete("kcht/v");
}

/* V292: 読んだ値は commit で指紋を確かめてから使う */
static uint16_t loaded_ms, loaded_quick;
static bool loaded_any;
static uint32_t loaded_fp;
static bool loaded_fp_found;

static int cb_set(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg) {
    if (settings_name_steq(name, "fp", NULL)) {
        loaded_fp_found = len == sizeof(loaded_fp) &&
                          read_cb(cb_arg, &loaded_fp, sizeof(loaded_fp)) == sizeof(loaded_fp);
        return 0;
    }
    uint16_t v;
    if (len != sizeof(v) || read_cb(cb_arg, &v, sizeof(v)) != sizeof(v)) {
        return 0;
    }
    if (settings_name_steq(name, "v", NULL) &&
        (v == 0 || (v >= KOBITOKEY_HOLD_TAP_TERM_MIN_MS && v <= KOBITOKEY_HOLD_TAP_TERM_MAX_MS))) {
        loaded_ms = v;
        loaded_any = true;
    } else if (settings_name_steq(name, "q", NULL) && quick_ok(v)) {
        loaded_quick = v;
        loaded_any = true;
    }
    return 0;
}

static int cb_commit(void) {
    if (!loaded_any) {
        return 0;
    }
    loaded_any = false;
    if (loaded_fp_found && loaded_fp == fingerprint()) {
        kobitokey_hold_tap_term_ms = saved_ms = loaded_ms;
        saved_quick = loaded_quick;
        quick_apply(loaded_quick);
    } else {
        /* コードの時間が変わった(か、指紋の無い V284〜V291 の保存): ファイルの値を使う */
        LOG_INF("hold-tap times changed in the firmware: dropping saved ones");
        settings_delete("kcht/v");
        settings_delete("kcht/q");
        settings_delete("kcht/fp");
    }
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(kobitokey_hold_tap_term, "kcht", NULL, cb_set, cb_commit, NULL);
