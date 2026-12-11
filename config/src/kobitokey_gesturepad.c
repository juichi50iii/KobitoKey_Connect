#include <stdint.h>
#include <string.h>

#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/init.h>
#include <stdio.h>
#include <stdlib.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/keymap.h>
#include <zmk/behavior.h>
#include <zmk/hid.h>
#include <zmk/endpoints.h>

#if defined(CONFIG_RGBLED_WIDGET)
#include <zmk_rgbled_widget/widget.h>
#endif

#include "kobitokey_gesturepad.h"
/* V163: 親機のパッドが何か送ったら、動作確認の見張りへ知らせる(右手=親機のパッドだけ。左手のパッドは位置で届く) */
#include <zephyr/sys/atomic.h>
#include <kobitokey_watch.h> /* V170: 電極の見張り(左手も使う) */
#if IS_ENABLED(CONFIG_KOBITOKEY_WATCH)
#define WATCH_PAD() kobitokey_watch_pad(0)
#else
#define WATCH_PAD()
#endif

#if defined(CONFIG_KOBITOKEY_HAPTIC)
#include "kobitokey_haptic.h"
#include "kobitokey_prefs.h"
#if IS_ENABLED(CONFIG_KOBITOKEY_SLEEP)
#include <kobitokey_sleep.h> /* V152: touching the pad counts as using the keyboard (ZMK does not see it) */
#endif
/* Pad buzzes from the settings page (kobitokey_prefs), starting from Kconfig. */
#define PAD_HAP_LOCK (kobitokey_prefs()->hap_pad_lock)
#define PAD_HAP_ZONE (kobitokey_prefs()->hap_pad_arm)
#define PAD_HAP_SCROLL (kobitokey_prefs()->hap_pad_tick)
#define PAD_HAP_FLICK (kobitokey_prefs()->hap_pad_flick)
#define PAD_HAP_TICK (kobitokey_prefs()->hap_pad_tick)
#endif

LOG_MODULE_REGISTER(kobitokey_gesturepad, LOG_LEVEL_INF);

#define GESTUREPAD_NODE DT_NODELABEL(gesturepad)
BUILD_ASSERT(DT_NODE_HAS_STATUS(GESTUREPAD_NODE, okay),
             "gesturepad is missing: the CY8CMBR3106S must be in the devicetree");

static const struct i2c_dt_spec gesturepad_i2c = I2C_DT_SPEC_GET(GESTUREPAD_NODE);
static const struct gpio_dt_spec gesturepad_hi =
    GPIO_DT_SPEC_GET(GESTUREPAD_NODE, hi_gpios);

/*
 * レジスタアドレスは CY8CMBR3xxx Register TRM (文書番号 001-92243) より。
 * メインのデータシート(001-92218)にはレジスタ区分(コンフィギュレー
 * ション/コマンド/ステータス)の範囲しか書かれておらず、個別アドレスは
 * こちらの別冊にしかない。
 *
 * SENSOR_EN や SLIDER1_CFG などスライダーを有効化する側の設定は、まだ
 * ここでは書いていない。しきい値・感度は実機でタッチしながら詰める
 * ものなので、データシートの数字だけを見て決め打ちすると外れる。
 * 工場出荷時設定のままで SLIDER1_POSITION が常に 0xFF(タッチなし)を
 * 返すなら、それが原因の可能性が高い ── 基板が届いたらここを埋める。
 */
#define REG_SLIDER1_POSITION 0xb0 /* 8bit, 0-254 = 位置, 255 = タッチなし */
#define REG_BUTTON_STAT      0xaa /* 16bit, bit0=CS0 ... bit15=CS15 */
#define REG_CTRL_CMD         0x86 /* 書き込んだ値のコマンドを実行する */
#define REG_SLIDER1_THRESHOLD 0x63 /* スライダーの指の判定のしきい値(1-255、工場出荷は128) */
#define REG_CONFIG_CRC       0x7e /* 設定領域(0x00-0x7D)のCRC。下位が0x7E、上位が0x7F */
#define REG_CTRL_CMD_ERR     0x89 /* 直前のコマンドの結果。0 = 正常、0xFE = CRC不一致 */
#define REG_FAMILY_ID        0x8f /* CY8CMBR3xxx は 0x9A */
#define CTRL_CMD_SAVE_CHECK_CRC 0x02 /* CRCを検証して、合えば設定を不揮発メモリへ保存する */
#define CTRL_CMD_SW_RESET    0xff /* ソフトウェアリセット: 基準(ベースライン)を取り直す */
#define REG_DIFFERENCE_COUNT 0xba /* センサー0〜15の差分カウント(各16bit、2バイトずつ) */

#define GESTUREPAD_NO_TOUCH 255

/*
 * HI パルスを受けてからI2Cを読みに行くまでの猶予。
 *
 * データシート上は読みに行けない理由は無いが、fold センサーのデバウンス
 * と同じ発想で、割り込みそのものからは間を置かずに専用ワークキューへ
 * 逃がすだけにしておく(I2C はそのワークキュー上でだけ触る)。
 */
#define GESTUREPAD_DEBOUNCE_MS 5

static struct k_work_q gesturepad_workq;
static K_THREAD_STACK_DEFINE(gesturepad_workq_stack,
                             CONFIG_KOBITOKEY_GESTUREPAD_WORKQ_STACK_SIZE);
static struct k_work_delayable gesturepad_read_work;
static struct gpio_callback gesturepad_hi_callback;

/* この2つは gesturepad_workq 上でしか触らないので、ロックなしで足りる。
 * kobitokey_gesturepad_position() から読まれる last_position だけは
 * 他のスレッドからも見られるが、int の読み書きは nRF52840 では
 * アトミックなので、ここでも特別な保護はしていない。 */
static int gesturepad_last_position = -1;
static int gesturepad_prev_position = -1;

/*
 * PC側で本当に効いているかをとりあえず確認するための、暫定のボリューム
 * 割り当て。「長押しでアームしてからジェスチャー」という本来やりたい
 * 形にはまだ入っていない ── なぞればそのまま音量が動く、検証専用の
 * 配線だと思ってほしい。
 *
 * 位置の生カウントを直接キーに変換すると感度が高すぎるので、haptic の
 * 距離ノッチ(haptic_pulse_by_distance)と同じやり方で、一定カウント
 * 分動くごとに1段としてまとめる。
 */
static int32_t gesturepad_volume_remainder;

/*
 * 誤動作防止のロック。触れただけでは音量/輝度は動かず、
 * HOLD_MS 動かさずに押さえ続けると1発振動してアームされ、そこから
 * 輝度/音量の調整が効く。最後の操作から LOCK_MS 経つと再びロックする。
 *
 * 状態は gesturepad_workq 上でしか触らない(タイマーも同じキュー)。
 */
static bool gesturepad_armed;

/*
 * 目盛り触覚。パッドを TICK_SPACING カウントごとのマスに区切り、指が隣の
 * マスへ入った瞬間に1回だけ鳴らす。動くたびに鳴らすのではなく、境界を
 * またいだときだけなので、物理ダイヤルのクリック感になる。-1 は基準なし。
 */
static int gesturepad_tick_cell = -1;
static int gesturepad_hold_anchor = -1;
static struct k_work_delayable gesturepad_arm_work;
static struct k_work_delayable gesturepad_lock_work;
static bool gesturepad_lock_forced; /* 長押し・キー入力による再ロック(触れていても閉じる) */

/*
 * 押さえている間(解除前)は、センサーからの通知を待たずにこちらから読む。
 * 指を止めると HI# が来なくなることがあり、触れた直後に一度「タッチなし」が
 * 混ざっただけで、長押しの数えが取り消されたまま二度と動かなくなる。
 * 「タッチなし」も NO_TOUCH_CONFIRM 回続くまでは離したと見なさない。
 */
#define GESTUREPAD_HOLD_POLL_MS 50

/*
 * チップは省電力で眠っていて、最初のI2Cアクセスには応答しない(NACK、
 * 実機ログでは -5)。そのアクセスで起きるので、少し待ってやり直せば通る。
 * 諦めてしまうと、指を止めた長押しではもう通知が来ず、二度と読まれない。
 */
#define GESTUREPAD_READ_RETRY_MS 10
/*
 * 5回(50ms)では、しばらく触らなかったあとの1発目が、起きるのを待ちきれずに
 * 捨てられて空振りになった。HI# は触れた瞬間の1回しか来ないので、捨てた
 * 触れ始めはあとから拾い直せない。30回(300ms)まで粘る。
 */
#define GESTUREPAD_READ_RETRY_MAX 30
static int gesturepad_read_retries;
#define GESTUREPAD_NO_TOUCH_CONFIRM 3
static int gesturepad_no_touch_count;

/*
 * 眠りから起きた直後は、触れた通知(HI#)が来ても、位置の読みがまだ「触れて
 * いない」のままのことがある。これを離したと読むと、触れ始めを丸ごと取り
 * こぼす(実機のログで、2回目のタップの触れ始めが -1 と読まれていた)。
 * 触れていないつもりのときに「触れていない」と読めたら、短い間隔で数回
 * 読み直してから、本当に何も無いと決める。
 */
#define GESTUREPAD_PHANTOM_RETRY_MS 20
#define GESTUREPAD_PHANTOM_RETRY_MAX 6
static int gesturepad_phantom_retries;

/*
 * 眠りから起きるのに約140msかかり、素早いタップ(100〜150ms)は、読める
 * ようになる前に終わってしまう。読めた時には、もう「触れていない」で、
 * タップを丸ごと取りこぼす(実機のログで、触れの通知はあったのに、位置は
 * 一度も読めなかった)。触れの通知が来て、読み直しても触れが見えなかった
 * ときは、読む前に終わった素早いタップとして数える。
 * 通知は触れていない間だけ数える(動いている最中の通知は関係ない)。
 */
static volatile bool gesturepad_hi_pending;

/*
 * 解除中のLED表示。レイヤー色と同じ「点きっぱなし」の枠を使う。
 *
 * ウィジェット(別リポジトリのフォーク)は、点灯中の色を led_layer_color に
 * 持ち、点滅のあとはその色へ戻す。その値と点灯指示のキュー(led_msgq)を
 * 外から借りて、解除中だけ黄色にしている。ウィジェット側の内部名に頼る
 * ので、フォークの該当箇所を変えたらここも合わせる必要がある。
 *
 * 右手(中央)は、解除時にレイヤー色を再計算させて元に戻す。左手(周辺)は
 * レイヤー色を持たないので、消すだけ。
 */
#if defined(CONFIG_RGBLED_WIDGET)
struct gesturepad_blink_item {
    uint8_t color;
    uint16_t duration_ms;
    uint16_t sleep_ms;
};
extern uint8_t led_layer_color;
extern struct k_msgq led_msgq;

static bool gp_free; /* 下(gp_count の近く)で使う。ここでは LED を点けるかどうかにだけ使う */

static void gesturepad_indicator_set(bool on, uint8_t color)
{
    /* V141: ロックなしのパッド(レイヤーごとの1区画)は、開いても LED を区画の色にしない。
     * レイヤーを変えて使うので、レイヤーの色のままで分かる。 */
    if (on && gp_free) {
        return;
    }
#if SHOW_LAYER_COLORS
    if (!on) {
        /* led_layer_color が今の層の色と食い違うので、再計算で戻る。 */
        rgbled_widget_refresh_layer_color();
        return;
    }
#endif
    led_layer_color = on ? color : 0;

    struct gesturepad_blink_item item = {.color = led_layer_color};

    k_msgq_put(&led_msgq, &item, K_NO_WAIT);
}
#else
static void gesturepad_indicator_set(bool on, uint8_t color)
{
    ARG_UNUSED(on);
    ARG_UNUSED(color);
}
#endif

/*
 * 解除中は、レイヤーが変わってもモードの色を優先する。
 *
 * オートマウスなどでレイヤーが切り替わると、ウィジェットが点きっぱなしの
 * 色をそのレイヤーの色に書き換えて、モードの表示が消える。レイヤーが
 * 変わるたびに、少し待ってモードの色を取り戻す(ウィジェット側の書き換えが
 * 先に済むよう、すぐではなく待つ)。右手(中央)だけ。左手はレイヤー色を
 * 持たず、書き換えられない。
 */
#if defined(CONFIG_RGBLED_WIDGET) && SHOW_LAYER_COLORS
#define GESTUREPAD_INDICATOR_REASSERT_MS 20
static struct k_work_delayable gesturepad_indicator_work;

static void gesturepad_indicator_work_handler(struct k_work *work);

static int gesturepad_layer_listener(const zmk_event_t *eh)
{
    if (as_zmk_layer_state_changed(eh) != NULL && gesturepad_armed) {
        k_work_reschedule_for_queue(&gesturepad_workq, &gesturepad_indicator_work,
                                    K_MSEC(GESTUREPAD_INDICATOR_REASSERT_MS));
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(gesturepad_layer, gesturepad_layer_listener);
ZMK_SUBSCRIPTION(gesturepad_layer, zmk_layer_state_changed);
#endif

/*
 * 長押しの判定(解除前は「解除」、解除中は「再ロック」)で、今回の触れ方では
 * もう使い終わったことを覚えておく。解除した指がまだ触れたままでも、
 * すぐ再ロックが始まらないようにするため。指を離すと下ろす。
 */
static bool gesturepad_hold_done;

/*
 * 解除も再ロックも「タップ→長押し」: 短くタップして、DOUBLE_TAP_MS 以内に
 * もう一度触れ、そのまま HOLD_MS 動かさずに押さえる。持ったときの手が
 * パッドに触れ続けただけでは、タップが無いので、解除されない。
 * この「タップの直後に触れ始めた」状態を、触れている間だけ持つ。
 */
static bool gesturepad_primed;

/* 解除の長押し: 止まった位置と時刻。 */
static int gesturepad_still_anchor = -1;
static int64_t gesturepad_still_since_ms;

/* unlock = "slide" のゾーン: 長押しでゾーンが決まったあと、はじく(スライド)のを待つ。 */
static bool gesturepad_zone_pending;
static int gesturepad_zone_pending_pos;
static int64_t gesturepad_zone_pending_ms;

/* 解除前のフリック判定用の速さ(カウント/秒)。触れ始めで0に戻す。 */
static int32_t gesturepad_prime_velocity;

/*
 * 解除のフリックの余韻を、調整として数えないための状態。解除したあとも、
 * はじいた指はまだ動いているので、そのまま数えると、解除のフリックが
 * 音量・スクロールなどの操作になってしまう。解除したら、指が止まる(または
 * 離れる)まで、パッドの操作を無視する。解除は、解除だけに専念させる。
 */
static bool gesturepad_unlock_swallow;
static int gesturepad_swallow_ref_pos;

/* tap モード(解除後の選択肢)の、止まった位置と時刻、1回の触れで1回だけ入力するための印。 */
static int gesturepad_tap_anchor = -1;
static int64_t gesturepad_tap_since_ms;
static bool gesturepad_tap_fired;
static int64_t gesturepad_swallow_still_since_ms;
static int64_t gesturepad_prime_last_ms;

/*
 * ptt モード(押して話す)で、いま話している最中か。開始を送ったら立て、終了を
 * 送ったら下ろす。押さえる位置と時刻、1回の触れで1回だけ、は tap モードの
 * 変数(gesturepad_tap_anchor / _since_ms / _fired)を共用する。
 */
static bool gesturepad_ptt_active;
static struct k_work_delayable gesturepad_ptt_max_work;

/*
 * 起動直後の誤爆よけ。折り畳みを開くときに手がパッドに触れていることが
 * あるので、起動から BOOT_GUARD_MS の間は解除の長押しを数えない。
 * 解除できるようになるのは、その後に次の2つを済ませてから:
 *
 *   - 指が触れていなければ、チップをリセットして基準を取り直す。
 *     起動の瞬間に触れていると、その状態を「触れていない」基準として
 *     覚えてしまい、あとの位置が不安定になりうる。触れている間は
 *     リセットしない(同じ誤った基準を作り直すだけなので)。
 *   - 触れていたら、その指を一度離すまで長押しを数えない。
 */
static bool gesturepad_guard_over;
static bool gesturepad_boot_recal_done;
static bool gesturepad_config_checked;
static struct k_work_delayable gesturepad_boot_work;

/*
 * ゾーン。キーマップの gesture_left / gesture_right ノードの子(zone1, zone2, ...)
 * の数が、そのままパッドの分割数になる。zone1 が一番上。
 *
 * 解除したときに押さえていた位置で、解除後に使うゾーンが決まる。位置は
 * 0 から POSITION_MAX まで(実機では 0-44 ほど)を、ゾーン数で等分する。
 * 各ゾーンには、キー指定(上げ・下げ・ダブルタップ)と、動き方(mode)を
 * キーマップの中で書く。
 */
#if IS_ENABLED(CONFIG_ZMK_SPLIT) && !IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
#define GESTUREPAD_THIS_NODE DT_NODELABEL(gesture_left)
#define GESTUREPAD_IS_CENTRAL 0
#else
#define GESTUREPAD_THIS_NODE DT_NODELABEL(gesture_right)
#define GESTUREPAD_IS_CENTRAL 1
#endif

#define GESTUREPAD_ZONE_MAX 5
/* 子ノードの数(この Zephyr には DT_CHILD_NUM_STATUS_OKAY が無いので、1ずつ足す)。 */
#define GESTUREPAD_COUNT_ONE(node) +1
#define GESTUREPAD_ZONE_COUNT (0 DT_FOREACH_CHILD_STATUS_OKAY(GESTUREPAD_THIS_NODE, GESTUREPAD_COUNT_ONE))

BUILD_ASSERT(GESTUREPAD_ZONE_COUNT >= 1 && GESTUREPAD_ZONE_COUNT <= GESTUREPAD_ZONE_MAX,
             "gesture_left / gesture_right の zone は 1〜5 個");

enum gesturepad_mode_kind {
    GESTUREPAD_MODE_STEP,
    GESTUREPAD_MODE_FLICK,
    GESTUREPAD_MODE_STEP_FLIP,
    GESTUREPAD_MODE_SCROLL,
    GESTUREPAD_MODE_TAP,
    GESTUREPAD_MODE_CYCLE,
    GESTUREPAD_MODE_PTT,
};

#define GESTUREPAD_ZONE_MODE(node) DT_ENUM_IDX_OR(node, mode, 0)
#define GESTUREPAD_ZONE_COLOR(node) DT_PROP_OR(node, led_color, 0)

/* 解除のしかた(キーマップの unlock。enum の並びと同じ順)。 */
enum gesturepad_unlock_kind {
    GESTUREPAD_UNLOCK_SLIDE, /* 長押しでゾーン確定 → はじいて解除(誤爆よけ) */
    GESTUREPAD_UNLOCK_HOLD,  /* 長押しだけで解除 */
};
#define GESTUREPAD_ZONE_UNLOCK(node) DT_ENUM_IDX_OR(node, unlock, GESTUREPAD_UNLOCK_SLIDE)

/* zone1(一番上)から順。キーマップに書いた値(最初の値)。 */
static const uint8_t gp_def_mode[GESTUREPAD_ZONE_COUNT] = {
    DT_FOREACH_CHILD_STATUS_OKAY_SEP(GESTUREPAD_THIS_NODE, GESTUREPAD_ZONE_MODE, (, ))};
static const uint8_t gp_def_unlock[GESTUREPAD_ZONE_COUNT] = {
    DT_FOREACH_CHILD_STATUS_OKAY_SEP(GESTUREPAD_THIS_NODE, GESTUREPAD_ZONE_UNLOCK, (, ))};
static const uint8_t gp_def_color[GESTUREPAD_ZONE_COUNT] = {
    DT_FOREACH_CHILD_STATUS_OKAY_SEP(GESTUREPAD_THIS_NODE, GESTUREPAD_ZONE_COLOR, (, ))};

/*
 * いま使っている区画(この半身のパッド)。設定ページから変えられる
 * (下の「設定ページから」)。gesturepad_workq の上で書き換える。
 */
static uint8_t gp_count = GESTUREPAD_ZONE_COUNT;
/*
 * V139(ユーザー「1区画を選んだ時だけ発動するようにしてあげよ！2区画以上なら絶対にまず区画を
 * 選ぶ必要があるから」): レイヤーごとのパッドで区画が1つのときは、ロックなし。触れたら
 * すぐその区画が使える。区画が2つ以上なら、今まで通り長押し(とスライド)で区画を選ぶ。
 * 全体のパッドはいつも今まで通り。
 */
static bool gp_free;
static uint8_t gesturepad_zone_mode[GESTUREPAD_ZONE_MAX];
static uint8_t gesturepad_zone_unlock[GESTUREPAD_ZONE_MAX];
static uint8_t gesturepad_zone_color_setting[GESTUREPAD_ZONE_MAX];
static uint16_t gp_notch = CONFIG_KOBITOKEY_GESTUREPAD_VOLUME_NOTCH;
static uint16_t gp_hold_ms = CONFIG_KOBITOKEY_GESTUREPAD_HOLD_MS;
static uint16_t gp_tap_ms = CONFIG_KOBITOKEY_GESTUREPAD_TAP_MS;
static uint16_t gp_dtap_ms = CONFIG_KOBITOKEY_GESTUREPAD_DOUBLE_TAP_MS;

/* 色の指定が無いゾーンは、上から緑・黄・赤・マゼンタ・青。 */
static const uint8_t gesturepad_zone_color_default[GESTUREPAD_ZONE_MAX] = {2, 3, 1, 5, 4};

static int gesturepad_zone;

/*
 * cycle モード(Rhino のビュー切り替えなど)の、今の選択肢の番号と、反対側にして
 * いるかどうか。キーボードは Rhino の今のビューを知らないので、自分で覚えて
 * おく。毎回、絶対的なビュー(bindings / double-bindings)を指定して送るので、
 * ずれても、次の操作でその場で直る。解除をまたいで残す。
 */
#if GESTUREPAD_IS_CENTRAL
static int8_t gesturepad_cycle_idx[GESTUREPAD_ZONE_MAX];
static bool gesturepad_cycle_flipped[GESTUREPAD_ZONE_MAX];
#endif

/* 一番上を0として、位置からゾーンの番号を求める。 */
static int gesturepad_zone_for_position(int position)
{
    int from_bottom = (position * gp_count) / (CONFIG_KOBITOKEY_GESTUREPAD_POSITION_MAX + 1);

    if (from_bottom > gp_count - 1) {
        from_bottom = gp_count - 1;
    }

    /* 位置が大きいほうが上(右手)。左右の基板は向きが逆に付くので、左手は
     * 位置が小さいほうが上になる。 */
    return IS_ENABLED(CONFIG_KOBITOKEY_GESTUREPAD_ZONE_REVERSED)
               ? from_bottom
               : (gp_count - 1 - from_bottom);
}

static uint8_t gesturepad_zone_color(int zone)
{
    return gesturepad_zone_color_setting[zone] != 0 ? gesturepad_zone_color_setting[zone]
                                                    : gesturepad_zone_color_default[zone];
}

/*
 * 「フリック」のゾーン(mode = "flick"): なぞった量で何度も出すのではなく、
 * 1回のスワイプで1回だけ出す(曲送りなど、連打するものではない操作向け)。
 * 触れ始めの位置から FLICK_DISTANCE 動いた瞬間に1回出し、指を離すまで
 * 次は出さない。
 */
static int gesturepad_flick_origin = -1;

/*
 * フリップ。連続して動くモード(ボリュームなど)で、勢いを付けて離すと、
 * 離した瞬間に FLIP_STEPS 段を一気に足す。ゆっくり離したときは足さず、
 * 今までどおり。時間をかけて動き続ける慣性にすると、離したあとに時差を
 * 置いて伸びる感じになって気持ち悪かったので、一足飛びにしている。
 *
 * 速さは、なぞっている間の「位置の変化 ÷ 時間」(カウント/秒)で持つ。
 */
/* この時間以上、新しい位置が取れていなければ「止まってから離した」と見なす。 */
#define GESTUREPAD_FLIP_STALE_MS 150
static int32_t gesturepad_velocity;       /* カウント/秒、符号つき */
static int64_t gesturepad_last_sample_ms;

/*
 * ダブルタップ。解除中に、触れてから TAP_MS 以内に動かさずに離したものを
 * 1回のタップと数え、DOUBLE_TAP_MS 以内にもう1回あれば、そのモードの
 * 「タップ」のバインディング(曲送りなら再生/停止)を出す。
 */
static int64_t gesturepad_touch_start_ms;
static int gesturepad_touch_start_pos;
static bool gesturepad_touch_moved;
static int64_t gesturepad_last_tap_ms = INT64_MIN / 2;

static bool gesturepad_flick_fired;

/* 物理キーの位置はここより小さい。これ以上は左手のパッドが右手へ送る位置。 */
#define GESTUREPAD_FIRST_VIRTUAL_POSITION 40

#if defined(CONFIG_RGBLED_WIDGET) && SHOW_LAYER_COLORS
static void gesturepad_indicator_work_handler(struct k_work *work)
{
    ARG_UNUSED(work);

    if (gesturepad_armed) {
        gesturepad_indicator_set(true, (gesturepad_ptt_active &&
                                        CONFIG_KOBITOKEY_GESTUREPAD_PTT_TALK_COLOR != 0)
                                           ? CONFIG_KOBITOKEY_GESTUREPAD_PTT_TALK_COLOR
                                           : gesturepad_zone_color(gesturepad_zone));
    }
}
#endif

/*
 * 解除する。position は、解除の長押しをした位置(ゾーンを決める)。
 * 長押しの途中(アーム用のタイマー)と、長い触れが離れたとき(下の
 * gesturepad_read_work_handler)の、2か所から呼ばれる。
 */
static void gesturepad_arm_at(int position, uint8_t haptic_effect)
{
    gesturepad_armed = true;
    gesturepad_volume_remainder = 0;
    /* アーム時点の位置を基準にして、そこからの動きだけを数える。 */
    gesturepad_prev_position = position;
    gesturepad_tick_cell =
        position / CONFIG_KOBITOKEY_GESTUREPAD_TICK_SPACING;

    gesturepad_zone = gesturepad_zone_for_position(position);
    gesturepad_flick_origin = position;
    gesturepad_flick_fired = false;
    gesturepad_last_tap_ms = INT64_MIN / 2;


    LOG_INF("gesturepad: armed, zone %d of %d", gesturepad_zone + 1, gp_count);
    gesturepad_indicator_set(true, gesturepad_zone_color(gesturepad_zone));

#if defined(CONFIG_KOBITOKEY_HAPTIC)
    /* 解除は1発、再ロックは「トゥットゥ」の2連打。0 は鳴らさない。 */
    if (haptic_effect != 0) {
        kobitokey_haptic_effect(haptic_effect);
    }
#else
    ARG_UNUSED(haptic_effect);
#endif

    k_work_reschedule_for_queue(&gesturepad_workq, &gesturepad_lock_work,
                                K_MSEC(CONFIG_KOBITOKEY_GESTUREPAD_LOCK_MS));
}

static void gesturepad_arm_work_handler(struct k_work *work)
{
    ARG_UNUSED(work);

    /* 解除中の「タップ→長押し」だけを扱う(再ロック)。解除は長押し
     * (gesturepad_read_work_handler)。 */
    if (gesturepad_last_position < 0 || gesturepad_hold_done || !gesturepad_guard_over ||
        !gesturepad_primed || !gesturepad_armed || gp_free) {
        return; /* ロックなしのパッドは、長押しで閉じない */
    }

    gesturepad_hold_done = true;

    /* 解除中の長押し: 再ロック。 */
    LOG_INF("gesturepad: lock by hold");
#if defined(CONFIG_KOBITOKEY_HAPTIC)
    /* キー入力や8秒での再ロックは鳴らさず、長押しのときだけ
     * 「閉じた」と分かるように鳴らす。 */
    kobitokey_haptic_double(PAD_HAP_LOCK,
                            CONFIG_KOBITOKEY_GESTUREPAD_LOCK_HAPTIC_GAP_MS);
#endif
    gesturepad_lock_forced = true;
    k_work_reschedule_for_queue(&gesturepad_workq, &gesturepad_lock_work, K_NO_WAIT);
}

static void gesturepad_ptt_stop(const char *why);

static void gesturepad_lock_work_handler(struct k_work *work)
{
    ARG_UNUSED(work);

    const bool was_armed = gesturepad_armed;

    /* 話している最中にキーを打ったなどで閉じるときは、音声入力も終わらせる。
     * (触れたままの自動ロックはここまで来ない。下の待ち直しで返る。) */
    if (gesturepad_ptt_active &&
        (gesturepad_lock_forced || gesturepad_last_position < 0)) {
        gesturepad_ptt_stop("lock");
    }

    /* 触れている間は、自動ロックで閉じない(スクロールしながら指を置いたままに
     * しているだけのとき)。離してからあらためて数える。長押しやキー入力による
     * 再ロックは、この待ち時間を通らずに閉じる(下の force 経路)。 */
    if (was_armed && gesturepad_last_position >= 0 && !gesturepad_lock_forced) {
        k_work_reschedule_for_queue(&gesturepad_workq, &gesturepad_lock_work,
                                    K_MSEC(CONFIG_KOBITOKEY_GESTUREPAD_LOCK_MS));
        return;
    }
    gesturepad_lock_forced = false;

    gesturepad_armed = false;
    gesturepad_unlock_swallow = false;
    gesturepad_tap_fired = false;
    gesturepad_tap_anchor = -1;
    gesturepad_volume_remainder = 0;
    gesturepad_tick_cell = -1;
    gesturepad_flick_origin = -1;
    gesturepad_flick_fired = false;

    if (was_armed) {
        gesturepad_indicator_set(false, 0);
    }

    LOG_INF("gesturepad: locked");
}

/*
 * キー入力で再ロックする。パッドの音量/輝度は「調整するための一時的な状態」
 * なので、キーを打ち始めたら閉じる。仮想位置(左手のパッド自身が送るもの)は
 * 除く。自分で自分をロックしてしまうため。
 *
 * 右手(中央)は左右どちらのキーも見える。左手は左手のキーだけ。
 */
static int gesturepad_key_listener(const zmk_event_t *eh)
{
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);

    if (ev != NULL && ev->state && gesturepad_armed &&
        ev->position < GESTUREPAD_FIRST_VIRTUAL_POSITION) {
        gesturepad_lock_forced = true;
        k_work_reschedule_for_queue(&gesturepad_workq, &gesturepad_lock_work,
                                    K_NO_WAIT);
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(gesturepad_key, gesturepad_key_listener);
ZMK_SUBSCRIPTION(gesturepad_key, zmk_position_state_changed);

/*
 * 1段ぶんの操作を出す。
 *
 * 右手(中央)は、ゾーンに書かれたキー指定をそのまま実行する。左手(周辺)は
 * HIDを持たず、キーを直接は出せないので、「左手の何番目のゾーンの何」を
 * 仮想のキー位置(40 + ゾーン×3 + 0上げ/1下げ/2ダブルタップ)にして、押して
 * 離したことにして右手へ送る。右手は、受け取った位置を、キーマップの
 * gesture_left の同じゾーンのキー指定に引き当てて実行する(下の
 * gesturepad_left_listener)。
 *
 * 左手は基板の向きの都合で、右へなぞると位置が減る。実機で輝度が逆に
 * 動いたので、左手は「上げ」「下げ」を入れ替えている(ZONE_REVERSED と同じ理由)。
 */
#define GESTUREPAD_BINDINGS_PER_ZONE 3

/* bindings の無いゾーン(scroll だけ許される)は、空の指定を3つ入れて幅をそろえる。 */
#define GESTUREPAD_ZONE_BINDINGS(node)                                                            \
    COND_CODE_1(DT_NODE_HAS_PROP(node, bindings),                                                 \
                (LISTIFY(DT_PROP_LEN(node, bindings), ZMK_KEYMAP_EXTRACT_BINDING, (, ), node)),   \
                ({0}, {0}, {0}))
/* 左手は、右手への受け渡しの番号(ゾーン×3)の都合で、すべて3つ固定。 */
#define GESTUREPAD_CHECK_ZONE(node)                                                               \
    BUILD_ASSERT(DT_NODE_HAS_PROP(node, bindings)                                                 \
                     ? (DT_PROP_LEN_OR(node, bindings, 0) == GESTUREPAD_BINDINGS_PER_ZONE)        \
                     : (GESTUREPAD_ZONE_MODE(node) == GESTUREPAD_MODE_SCROLL),                    \
                 "zone の bindings は「上げ」「下げ」「ダブルタップ」の3つ"                       \
                 "(使わないものは &none)。書かずに済むのは mode = \"scroll\" のゾーンだけ");

/* 右手は、tap のゾーンだけ、選択肢の数を1〜5で選べる(double-bindings は同じ数)。 */
#define GESTUREPAD_CHECK_ZONE_RIGHT(node)                                                         \
    BUILD_ASSERT(DT_NODE_HAS_PROP(node, bindings)                                                 \
                     ? (DT_PROP_LEN_OR(node, bindings, 0) == GESTUREPAD_BINDINGS_PER_ZONE ||      \
                        ((GESTUREPAD_ZONE_MODE(node) == GESTUREPAD_MODE_TAP ||                    \
                          GESTUREPAD_ZONE_MODE(node) == GESTUREPAD_MODE_CYCLE) &&                  \
                         DT_PROP_LEN_OR(node, bindings, 0) >= 1 &&                                \
                         DT_PROP_LEN_OR(node, bindings, 0) <= 5))                                 \
                     : (GESTUREPAD_ZONE_MODE(node) == GESTUREPAD_MODE_SCROLL),                    \
                 "zone の bindings は3つ(上げ・下げ・ダブルタップ)。tap / pick のゾーンだけ "         \
                 "1〜5個の選択肢にできる。書かずに済むのは scroll のゾーンだけ");                \
    BUILD_ASSERT(!DT_NODE_HAS_PROP(node, double_bindings) ||                                      \
                     ((GESTUREPAD_ZONE_MODE(node) == GESTUREPAD_MODE_TAP ||                       \
                       GESTUREPAD_ZONE_MODE(node) == GESTUREPAD_MODE_CYCLE) &&                     \
                      DT_PROP_LEN_OR(node, double_bindings, 0) ==                                 \
                          DT_PROP_LEN_OR(node, bindings, 0)),                                     \
                 "double-bindings は tap のゾーンだけ、bindings と同じ数で書く");

DT_FOREACH_CHILD_STATUS_OKAY(DT_NODELABEL(gesture_left), GESTUREPAD_CHECK_ZONE)
DT_FOREACH_CHILD_STATUS_OKAY(DT_NODELABEL(gesture_right), GESTUREPAD_CHECK_ZONE_RIGHT)

/* ゾーンの bindings の数(書かない scroll は、空の3つ分)。 */
#define GESTUREPAD_ZONE_BINDING_COUNT(node)                                                       \
    COND_CODE_1(DT_NODE_HAS_PROP(node, bindings), (DT_PROP_LEN(node, bindings)), (3))

/* double-bindings(tap のダブルタップ用)の取り出し。ZMK の取り出しは bindings 固定なので、写した。 */
#define GESTUREPAD_EXTRACT_DOUBLE(idx, node)                                                      \
    {                                                                                             \
        .behavior_dev = DEVICE_DT_NAME(DT_PHANDLE_BY_IDX(node, double_bindings, idx)),            \
        .param1 = COND_CODE_0(DT_PHA_HAS_CELL_AT_IDX(node, double_bindings, idx, param1), (0),    \
                              (DT_PHA_BY_IDX(node, double_bindings, idx, param1))),               \
        .param2 = COND_CODE_0(DT_PHA_HAS_CELL_AT_IDX(node, double_bindings, idx, param2), (0),    \
                              (DT_PHA_BY_IDX(node, double_bindings, idx, param2))),               \
    }
#define GESTUREPAD_ZERO_BINDING(idx, node) {0}
#define GESTUREPAD_ZONE_DOUBLES(node)                                                             \
    COND_CODE_1(DT_NODE_HAS_PROP(node, double_bindings),                                          \
                (LISTIFY(DT_PROP_LEN(node, double_bindings), GESTUREPAD_EXTRACT_DOUBLE, (, ),     \
                         node)),                                                                  \
                (LISTIFY(GESTUREPAD_ZONE_BINDING_COUNT(node), GESTUREPAD_ZERO_BINDING, (, ),      \
                         node)))

#if GESTUREPAD_IS_CENTRAL
/* キーマップに書いた値(最初の値)。いま使うのは下の gp_rb / gp_lb。 */
static const struct zmk_behavior_binding gesturepad_right_bindings[] = {
    DT_FOREACH_CHILD_STATUS_OKAY_SEP(DT_NODELABEL(gesture_right), GESTUREPAD_ZONE_BINDINGS, (, ))};
static const struct zmk_behavior_binding gesturepad_right_doubles[] = {
    DT_FOREACH_CHILD_STATUS_OKAY_SEP(DT_NODELABEL(gesture_right), GESTUREPAD_ZONE_DOUBLES, (, ))};
static const uint8_t gesturepad_right_count[] = {DT_FOREACH_CHILD_STATUS_OKAY_SEP(
    DT_NODELABEL(gesture_right), GESTUREPAD_ZONE_BINDING_COUNT, (, ))};

/* 右手の bindings は、ゾーンごとに数が違うので、そのゾーンの先頭の位置を数える。 */
static int gesturepad_right_offset(int zone)
{
    int off = 0;

    for (int i = 0; i < zone; i++) {
        off += gesturepad_right_count[i];
    }

    return off;
}

static const struct zmk_behavior_binding gesturepad_left_bindings[] = {
    DT_FOREACH_CHILD_STATUS_OKAY_SEP(DT_NODELABEL(gesture_left), GESTUREPAD_ZONE_BINDINGS, (, ))};

static const uint8_t gesturepad_left_zone_mode[] = {
    DT_FOREACH_CHILD_STATUS_OKAY_SEP(DT_NODELABEL(gesture_left), GESTUREPAD_ZONE_MODE, (, ))};
static const uint8_t gesturepad_left_zone_unlock[] = {
    DT_FOREACH_CHILD_STATUS_OKAY_SEP(DT_NODELABEL(gesture_left), GESTUREPAD_ZONE_UNLOCK, (, ))};
static const uint8_t gesturepad_left_zone_color[] = {
    DT_FOREACH_CHILD_STATUS_OKAY_SEP(DT_NODELABEL(gesture_left), GESTUREPAD_ZONE_COLOR, (, ))};
#define GP_LEFT_DT_COUNT ARRAY_SIZE(gesturepad_left_zone_mode)

/* いま使うキー。右手は区画ごとに選択肢 gp_rn 個(tap は 1〜5)とダブルタップ用。
 * 左手は区画ごとに3つ(左手が送ってくる仮想の位置を引き当てる)と動き方。 */
#define GP_CHOICES 5
static struct zmk_behavior_binding gp_rb[GESTUREPAD_ZONE_MAX][GP_CHOICES];
static struct zmk_behavior_binding gp_rd[GESTUREPAD_ZONE_MAX][GP_CHOICES];
static uint8_t gp_rn[GESTUREPAD_ZONE_MAX];
static struct zmk_behavior_binding gp_lb[GESTUREPAD_ZONE_MAX][GESTUREPAD_BINDINGS_PER_ZONE];
static uint8_t gp_lmode[GESTUREPAD_ZONE_MAX];
static uint8_t gp_lcount;

/*
 * スクロールのゾーン: 1目盛りぶん、マウスのホイールを動かす。キー指定は
 * 使わず、HIDのマウスレポートに直接積む(トラックボールのスクロールと
 * 同じ経路。受け取る側のホイールの分解能の設定に応じて、1あたりの量が
 * 変わるので、SCROLL_UNITS で調整する)。
 */
static void gesturepad_scroll_tick(bool up)
{
    WATCH_PAD();
    const int16_t units = CONFIG_KOBITOKEY_GESTUREPAD_SCROLL_UNITS *
                          ((up != IS_ENABLED(CONFIG_KOBITOKEY_GESTUREPAD_SCROLL_INVERT)) ? 1 : -1);

    zmk_hid_mouse_scroll_update(0, units);
    zmk_endpoints_send_mouse_report();
    zmk_hid_mouse_scroll_set(0, 0);
}

static void gesturepad_invoke(const struct zmk_behavior_binding *binding, bool pressed)
{
    if (pressed) {
        WATCH_PAD();
    }
    const struct zmk_behavior_binding_event event = {
        .layer = 0,
        .position = 0,
        .timestamp = k_uptime_get(),
#if IS_ENABLED(CONFIG_ZMK_SPLIT)
        .source = ZMK_POSITION_STATE_CHANGE_SOURCE_LOCAL,
#endif
    };

    /* bindings の無いゾーン(scroll のダブルタップ)は何もしない。 */
    if (binding->behavior_dev == NULL) {
        return;
    }

    (void)zmk_behavior_invoke_binding(binding, event, pressed);
}

/*
 * 左手のパッドが送ってきた位置を、キーマップの gesture_left の
 * ゾーンのキー指定に引き当てて実行する。
 *
 * この位置は物理キーではないので、キーマップ本体には渡さずここで
 * 止める(渡されると、範囲外の位置として扱われてしまう)。
 */
static int gesturepad_left_listener(const zmk_event_t *eh)
{
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);

    if (ev == NULL || ev->source == ZMK_POSITION_STATE_CHANGE_SOURCE_LOCAL ||
        ev->position < GESTUREPAD_FIRST_VIRTUAL_POSITION) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    const uint32_t index = ev->position - GESTUREPAD_FIRST_VIRTUAL_POSITION;

    if (index < gp_lcount * GESTUREPAD_BINDINGS_PER_ZONE) {
        const uint32_t zone = index / GESTUREPAD_BINDINGS_PER_ZONE;
        const uint32_t which = index % GESTUREPAD_BINDINGS_PER_ZONE;

        if (gp_lmode[zone] == GESTUREPAD_MODE_SCROLL && which < 2) {
            /* スクロールのゾーン: 押した瞬間にホイールを動かす(離した方は無視)。 */
            if (ev->state) {
                gesturepad_scroll_tick(which == 0);
            }
        } else {
            gesturepad_invoke(&gp_lb[zone][which], ev->state);
        }
    }

    return ZMK_EV_EVENT_HANDLED;
}

ZMK_LISTENER(gesturepad_left, gesturepad_left_listener);
ZMK_SUBSCRIPTION(gesturepad_left, zmk_position_state_changed);
#endif

static void gesturepad_send_binding(int which)
{
    const int64_t now = k_uptime_get();

    LOG_INF("gesturepad: send zone %d, binding %d", gesturepad_zone + 1, which);

#if GESTUREPAD_IS_CENTRAL
    const struct zmk_behavior_binding *binding =
        &gp_rb[gesturepad_zone][which];

    gesturepad_invoke(binding, true);
    k_msleep(CONFIG_KOBITOKEY_GESTUREPAD_KEY_HOLD_MS);
    gesturepad_invoke(binding, false);
    ARG_UNUSED(now);
#else
    const uint32_t position = GESTUREPAD_FIRST_VIRTUAL_POSITION +
                              gesturepad_zone * GESTUREPAD_BINDINGS_PER_ZONE + which;

    raise_zmk_position_state_changed((struct zmk_position_state_changed){
        .source = ZMK_POSITION_STATE_CHANGE_SOURCE_LOCAL,
        .position = position,
        .state = true,
        .timestamp = now,
    });

    /*
     * 押している間を空ける。メディア系のキーは一瞬でも通るが、スクロール
     * (押している間だけ動く)と、Ctrl/Cmd 付きのショートカット(修飾キーが
     * OSに届く前に離れてしまう)は、同じ瞬間に離すと動かなかった。
     * このスレッドはパッド専用なので、待っても他を止めない。
     */
    k_msleep(CONFIG_KOBITOKEY_GESTUREPAD_KEY_HOLD_MS);

    raise_zmk_position_state_changed((struct zmk_position_state_changed){
        .source = ZMK_POSITION_STATE_CHANGE_SOURCE_LOCAL,
        .position = position,
        .state = false,
        .timestamp = k_uptime_get(),
    });
#endif
}

static void gesturepad_send_step(bool up)
{
    gesturepad_send_binding((up != IS_ENABLED(CONFIG_KOBITOKEY_GESTUREPAD_ZONE_REVERSED)) ? 0 : 1);
}

/* tap のゾーンの選択肢の数(右手は 1〜5 を選べる。左手は3つ固定)。 */
static int gesturepad_choice_count(int zone)
{
#if GESTUREPAD_IS_CENTRAL
    return gp_rn[zone] ? gp_rn[zone] : 1;
#else
    ARG_UNUSED(zone);
    return GESTUREPAD_BINDINGS_PER_ZONE;
#endif
}

/*
 * tap モードで解除したあとの選択肢の番号。パッド全体を選択肢の数で等分して、
 * 位置が属する選択肢を、上から 0, 1, ... で返す(ゾーンの向きと同じ数え方)。
 * 3つなら1つが約17mm、4つなら約12mm。
 */
static int gesturepad_tap_index(int position)
{
    const int total = CONFIG_KOBITOKEY_GESTUREPAD_POSITION_MAX + 1;
    const int n = gesturepad_choice_count(gesturepad_zone);
    int sub = position * n / total;

    if (sub < 0) {
        sub = 0;
    } else if (sub > n - 1) {
        sub = n - 1;
    }

    return IS_ENABLED(CONFIG_KOBITOKEY_GESTUREPAD_ZONE_REVERSED) ? sub : (n - 1 - sub);
}

static void gesturepad_send_tap(void)
{
    if (gesturepad_zone_mode[gesturepad_zone] == GESTUREPAD_MODE_CYCLE) {
#if GESTUREPAD_IS_CENTRAL
        /*
         * cycle のダブルタップ: 今の選択肢の、反対側と元を行き来する(Top ↔ Bottom)。
         * 反対側が無い選択肢(&none)では、何もしない。
         */
        const int z = gesturepad_zone;
        const int idx = gesturepad_cycle_idx[z];

        if (gp_rd[z][idx].behavior_dev != NULL) {
            gesturepad_cycle_flipped[z] = !gesturepad_cycle_flipped[z];

            const struct zmk_behavior_binding *binding =
                gesturepad_cycle_flipped[z] ? &gp_rd[z][idx] : &gp_rb[z][idx];

            LOG_INF("gesturepad: cycle %d %s", idx + 1, gesturepad_cycle_flipped[z] ? "flipped" : "front");
            gesturepad_invoke(binding, true);
            k_msleep(CONFIG_KOBITOKEY_GESTUREPAD_KEY_HOLD_MS);
            gesturepad_invoke(binding, false);
        }
#endif
        return;
    }

    if (gesturepad_zone_mode[gesturepad_zone] == GESTUREPAD_MODE_TAP) {
#if GESTUREPAD_IS_CENTRAL
        /*
         * tap のゾーンのダブルタップ: 触れた場所の選択肢の、もう一方(double-bindings)。
         * 入力しても、ロックには戻らない(通常の自動ロックだけ)。
         */
        const int idx = gesturepad_tap_index(gesturepad_touch_start_pos);
        const struct zmk_behavior_binding *binding =
            &gp_rd[gesturepad_zone][idx];

        LOG_INF("gesturepad: double tap, choice %d", idx + 1);
        gesturepad_invoke(binding, true);
        k_msleep(CONFIG_KOBITOKEY_GESTUREPAD_KEY_HOLD_MS);
        gesturepad_invoke(binding, false);
        gesturepad_tap_fired = true;
#endif
        return;
    }

    gesturepad_send_binding(2);
}

/*
 * ptt モード(押して話す)。開始は振動1発、終了は再ロックと同じ「トゥットゥ」。
 * 話している間は LED を PTT_TALK_COLOR にして、終わったらゾーンの色に戻す。
 * 音声入力は開始・終了が同じキーで切り替わる(macOS の Dictation、Windows の
 * Win+H)ので、どちらも押して離す1回だけを送る。
 */
static void gesturepad_ptt_start(void)
{
    gesturepad_ptt_active = true;
    LOG_INF("gesturepad: ptt start at %d", gesturepad_tap_anchor);

#if defined(CONFIG_KOBITOKEY_HAPTIC)
    kobitokey_haptic_effect(PAD_HAP_ZONE);
#endif
    if (CONFIG_KOBITOKEY_GESTUREPAD_PTT_TALK_COLOR != 0) {
        gesturepad_indicator_set(true, CONFIG_KOBITOKEY_GESTUREPAD_PTT_TALK_COLOR);
    }

    gesturepad_send_binding(0);
    k_work_reschedule_for_queue(&gesturepad_workq, &gesturepad_ptt_max_work,
                                K_MSEC(CONFIG_KOBITOKEY_GESTUREPAD_PTT_MAX_MS));
}

static void gesturepad_ptt_stop(const char *why)
{
    if (!gesturepad_ptt_active) {
        return;
    }

    gesturepad_ptt_active = false;
    k_work_cancel_delayable(&gesturepad_ptt_max_work);
    LOG_INF("gesturepad: ptt stop (%s)", why);

    gesturepad_send_binding(1);
#if defined(CONFIG_KOBITOKEY_HAPTIC)
    kobitokey_haptic_double(PAD_HAP_LOCK,
                            CONFIG_KOBITOKEY_GESTUREPAD_LOCK_HAPTIC_GAP_MS);
#endif
    if (gesturepad_armed && CONFIG_KOBITOKEY_GESTUREPAD_PTT_TALK_COLOR != 0) {
        gesturepad_indicator_set(true, gesturepad_zone_color(gesturepad_zone));
    }
}

static void gesturepad_ptt_max_work_handler(struct k_work *work)
{
    ARG_UNUSED(work);

    /* 離れが読めないまま長く経った: 保険として終わらせる(同じ触れでは再開しない)。 */
    gesturepad_ptt_stop("too long");
}

/* スクロールの1目盛り。キーを押している間は空けない(連続して出すため)。 */
static void gesturepad_send_scroll(bool up)
{
#if GESTUREPAD_IS_CENTRAL
    gesturepad_scroll_tick(up);
#else
    const uint32_t which = (up != IS_ENABLED(CONFIG_KOBITOKEY_GESTUREPAD_ZONE_REVERSED)) ? 0 : 1;
    const uint32_t position = GESTUREPAD_FIRST_VIRTUAL_POSITION +
                              gesturepad_zone * GESTUREPAD_BINDINGS_PER_ZONE + which;
    const int64_t now = k_uptime_get();

    raise_zmk_position_state_changed((struct zmk_position_state_changed){
        .source = ZMK_POSITION_STATE_CHANGE_SOURCE_LOCAL,
        .position = position,
        .state = true,
        .timestamp = now,
    });
    raise_zmk_position_state_changed((struct zmk_position_state_changed){
        .source = ZMK_POSITION_STATE_CHANGE_SOURCE_LOCAL,
        .position = position,
        .state = false,
        .timestamp = now,
    });
#endif
}

/*
 * 動いた量を、SCROLL_COUNTS_PER_UNIT カウントごとに1目盛りにまとめて出す。
 * 端数は持ち越す(離したら捨てる)。1回の読み取りで進める量には上限を付ける。
 */
static int32_t gesturepad_scroll_remainder;

static void gesturepad_scroll_by_distance(int32_t delta)
{
    const int32_t per = CONFIG_KOBITOKEY_GESTUREPAD_SCROLL_COUNTS_PER_UNIT;
    int32_t budget = 12;
    bool sent = false;

    gesturepad_scroll_remainder += delta;

    while (gesturepad_scroll_remainder >= per && budget-- > 0) {
        gesturepad_scroll_remainder -= per;
        gesturepad_send_scroll(true);
        sent = true;
    }

    while (gesturepad_scroll_remainder <= -per && budget-- > 0) {
        gesturepad_scroll_remainder += per;
        gesturepad_send_scroll(false);
        sent = true;
    }

#if defined(CONFIG_KOBITOKEY_HAPTIC)
    /* 動いた読み取りにつき1回(1目盛りごとに鳴らすと、速いときに詰まる)。
     * 最短間隔(HAPTIC_COOLDOWN_MS)は他の振動と共有されている。 */
    if (sent) {
        kobitokey_haptic_effect(PAD_HAP_SCROLL);
    }
#endif
}

static void gesturepad_volume_by_distance(int32_t delta)
{
    const int32_t notch = gp_notch;

    if (notch <= 0) {
        return;
    }

    gesturepad_volume_remainder += delta;

    while (gesturepad_volume_remainder >= notch) {
        gesturepad_volume_remainder -= notch;
        gesturepad_send_step(true);
    }

    while (gesturepad_volume_remainder <= -notch) {
        gesturepad_volume_remainder += notch;
        gesturepad_send_step(false);
    }
}

static int gesturepad_read_u8(uint8_t reg, uint8_t *value)
{
    return i2c_reg_read_byte_dt(&gesturepad_i2c, reg, value);
}

static int gesturepad_read_u16(uint8_t reg, uint16_t *value)
{
    uint8_t buf[2];
    int ret = i2c_burst_read_dt(&gesturepad_i2c, reg, buf, sizeof(buf));

    if (ret != 0) {
        return ret;
    }

    /* リトルエンディアン(下位バイトが先のアドレス)。BUTTON_STAT の
     * ビット割り当て(表1.5.93)が bit0=CS0 から始まっているのと符合する。 */
    *value = (uint16_t)buf[0] | ((uint16_t)buf[1] << 8);

    return 0;
}

/*
 * 1回のタップを数える。解除前も数える(「タップ→長押し」の前半になる)。
 * 解除中に、続けてもう1回あれば、ダブルタップとして、ゾーンの「タップ」の
 * バインディングを出す。
 */
static void gesturepad_count_tap(int64_t now)
{
    if (gesturepad_armed &&
        now - gesturepad_last_tap_ms <= gp_dtap_ms) {
        gesturepad_last_tap_ms = INT64_MIN / 2;
        /* 振動は付けない。ダブルタップの直後は指がもう離れていて、
         * 鳴らしても手に伝わらない。 */
        gesturepad_send_tap();
    } else {
        gesturepad_last_tap_ms = now;
    }
}

/*
 * HI が降りるたびに呼ばれる。まだタップ/長押し判定は無く、読めた値を
 * ログに出すだけ ── 基板到着後の疎通確認と、この先の骨格の両方を兼ねる。
 *
 * 動作確認をしやすくするため、位置が前回から動いていたら振動させ
 * (トラックボールのスクロールとは別のエフェクトで、CONFIG_KOBITOKEY_
 * GESTUREPAD_HAPTIC_EFFECT参照)、あわせて暫定でボリュームアップ/
 * ダウンも送る(PC側でも実際に効いているかを見るための検証用配線)。
 * ジェスチャー判定(タップ/長押し/長押しアーム後にスクロール変換、
 * など本来やりたい形)はまだ無い。
 */
static void gesturepad_read_work_handler(struct k_work *work)
{
    uint8_t raw_position = GESTUREPAD_NO_TOUCH;
    uint16_t button_stat = 0;
    int ret;

    ARG_UNUSED(work);

    ret = gesturepad_read_u8(REG_SLIDER1_POSITION, &raw_position);
    if (ret == 0) {
        ret = gesturepad_read_u16(REG_BUTTON_STAT, &button_stat);
    }
    if (ret != 0) {
        if (gesturepad_read_retries++ < GESTUREPAD_READ_RETRY_MAX) {
            k_work_reschedule_for_queue(&gesturepad_workq, &gesturepad_read_work,
                                        K_MSEC(GESTUREPAD_READ_RETRY_MS));
        } else {
            LOG_WRN("gesture pad read failed (%d), giving up", ret);
            gesturepad_read_retries = 0;
        }
        return;
    }
    gesturepad_read_retries = 0;

    if (raw_position == GESTUREPAD_NO_TOUCH) {
        if (gesturepad_prev_position < 0) {
            if (gesturepad_phantom_retries < GESTUREPAD_PHANTOM_RETRY_MAX) {
                gesturepad_phantom_retries++;
                k_work_reschedule_for_queue(&gesturepad_workq, &gesturepad_read_work,
                                            K_MSEC(GESTUREPAD_PHANTOM_RETRY_MS));
                return;
            }
            gesturepad_phantom_retries = 0;

            if (gesturepad_hi_pending) {
                gesturepad_hi_pending = false;
                LOG_INF("gesturepad: tap missed while waking; counted as a tap");
                gesturepad_count_tap(k_uptime_get());
            }
        }

        /* 話している最中も、一瞬の欠けで音声入力を止めないよう、確かめ直す。 */
        if (((!gesturepad_hold_done && gesturepad_hold_anchor >= 0) || gesturepad_ptt_active) &&
            ++gesturepad_no_touch_count < GESTUREPAD_NO_TOUCH_CONFIRM) {
            /* 押さえている最中の一瞬の欠けかもしれない。確かめ直す。 */
            k_work_reschedule_for_queue(&gesturepad_workq, &gesturepad_read_work,
                                        K_MSEC(GESTUREPAD_HOLD_POLL_MS));
            return;
        }
    } else {
        gesturepad_no_touch_count = 0;
        gesturepad_phantom_retries = 0;
        gesturepad_hi_pending = false;
    }

    gesturepad_last_position =
        (raw_position == GESTUREPAD_NO_TOUCH) ? -1 : (int)raw_position;

    LOG_INF("gesturepad: position=%d button_stat=0x%04x",
            gesturepad_last_position, button_stat);

#if defined(CONFIG_KOBITOKEY_GESTUREPAD_DEBUG_DIFF)
    /*
     * 診断用: チップの生の信号(差分カウント)。指を離したあとも「触れている」と
     * 答え続けるのが、チップの判定の遅れなのか、信号そのものが下がらないのかを
     * 切り分ける。0でないセンサーだけを出す。
     */
    {
        uint8_t raw[32];
        char line[128];
        size_t n = 0;

        if (i2c_burst_read_dt(&gesturepad_i2c, REG_DIFFERENCE_COUNT, raw, sizeof(raw)) == 0) {
            for (int i = 0; i < 16 && n + 12 < sizeof(line); i++) {
                const int16_t v = (int16_t)((uint16_t)raw[i * 2] | ((uint16_t)raw[i * 2 + 1] << 8));

                if (v != 0) {
                    n += snprintf(line + n, sizeof(line) - n, " s%d=%d", i, v);
                }
            }
            line[n] = '\0';
            LOG_INF("gesturepad: diff%s", n ? line : " (all zero)");
        }
    }
#endif

    /* 勢いを付けて離したら、その向きに FLIP_STEPS 段を一気に足す。 */
    if (gesturepad_last_position < 0 && gesturepad_prev_position >= 0 &&
        gesturepad_armed && !gesturepad_unlock_swallow &&
        gesturepad_zone_mode[gesturepad_zone] == GESTUREPAD_MODE_STEP_FLIP) {
        const int64_t age = k_uptime_get() - gesturepad_last_sample_ms;

        LOG_INF("gesturepad: release speed %d counts/s (age %d ms)",
                (int)gesturepad_velocity, (int)age);

        if (age <= GESTUREPAD_FLIP_STALE_MS &&
            abs(gesturepad_velocity) >= CONFIG_KOBITOKEY_GESTUREPAD_INERTIA_THRESHOLD) {
            for (int i = 0; i < CONFIG_KOBITOKEY_GESTUREPAD_FLIP_STEPS; i++) {
                gesturepad_send_step(gesturepad_velocity > 0);
            }
            gesturepad_velocity = 0;
        }
    }

    {
        const int64_t now = k_uptime_get();
        const int prev = gesturepad_prev_position;

#if IS_ENABLED(CONFIG_KOBITOKEY_SLEEP)
        if (gesturepad_last_position >= 0) {
            kobitokey_sleep_kick();
        }
#endif
        if (gesturepad_last_position >= 0 && prev < 0) {
            gesturepad_touch_start_ms = now;
            gesturepad_touch_start_pos = gesturepad_last_position;
            gesturepad_touch_moved = false;
            gesturepad_still_anchor = gesturepad_last_position;
            gesturepad_still_since_ms = now;
            gesturepad_zone_pending = false;
            gesturepad_prime_velocity = 0;
            gesturepad_prime_last_ms = now;
            /* 直前にタップがあれば、この触れ方は「タップ→長押し」の後半になりうる。 */
            /* 「タップ→長押し」は、解除中の再ロックにだけ使う(解除は長押し)。 */
            gesturepad_primed =
                gesturepad_armed &&
                now - gesturepad_last_tap_ms <= gp_dtap_ms;
        } else if (gesturepad_last_position >= 0 &&
                   abs(gesturepad_last_position - gesturepad_touch_start_pos) >
                       CONFIG_KOBITOKEY_GESTUREPAD_HOLD_TOLERANCE) {
            gesturepad_touch_moved = true;
        } else if (gesturepad_last_position < 0 && prev >= 0 && !gesturepad_touch_moved &&
                   !gesturepad_hold_done &&
                   now - gesturepad_touch_start_ms <= gp_tap_ms) {
            /* 1回のタップ(解除前も数える。「タップ→長押し」の前半になる)。 */
            gesturepad_count_tap(now);
        }

    }

    /*
     * 解除: 解除したいゾーンで ZONE_HOLD_MS 動かさずに押さえる(長押し)。
     * 止まった位置でゾーンが決まり、合図の振動が1発鳴る。そのゾーンの unlock が
     * "hold" ならそのまま解除、"slide" ならそこからはじくと解除(下)。
     * 離れの検出に頼らない(眠りの直後は、離れをチップが報告しないことがある)。
     * 解除中の長押しは、なぞる途中で止まるのと区別できないので、解除前だけ。
     */
    /* 触れている間の速さ(速かったほうを重く見る。離す直前に減速しても、
     * はじいた勢いを拾う)。 */
    if (gesturepad_last_position >= 0 && gesturepad_prev_position >= 0) {
        const int64_t tv = k_uptime_get();
        const int64_t dtv = tv - gesturepad_prime_last_ms;

        if (dtv > 0 && dtv <= GESTUREPAD_FLIP_STALE_MS) {
            const int32_t inst =
                (int32_t)((gesturepad_last_position - gesturepad_prev_position) * 1000 / dtv);

            gesturepad_prime_velocity = (abs(inst) > abs(gesturepad_prime_velocity))
                                            ? inst
                                            : (gesturepad_prime_velocity * 3 + inst) / 4;
        } else {
            gesturepad_prime_velocity = 0;
        }
        gesturepad_prime_last_ms = tv;
    }

    /* V139: ロックなしのパッド: 触れたらすぐ開く(合図の振動なし、解除の動きも飲み込まない)。 */
    if (gp_free && !gesturepad_armed && gesturepad_guard_over && gesturepad_last_position >= 0) {
        LOG_INF("gesturepad: free pad; open at %d", gesturepad_last_position);
        gesturepad_arm_at(gesturepad_last_position, 0);
    }

    /*
     * 解除のしかたはゾーンごと(キーマップの unlock):
     *   hold : 長押しだけで解除。
     *   slide: 長押しでゾーンが決まって振動1発 → FLICK_UNLOCK_WINDOW_MS 以内に
     *          はじく(スライド)と解除。握っただけでは解除されない(誤爆よけ)。
     */
    if (!gesturepad_armed && gesturepad_guard_over && !gesturepad_hold_done &&
        gesturepad_last_position >= 0) {
        const int64_t t = k_uptime_get();
        int unlock_pos = -1;
        int unlock_haptic = 0;

        if (gesturepad_zone_pending) {
            /* slide: ゾーンが決まったあとの、はじき(速さと動いた量の両方を見る)。 */
            if (abs(gesturepad_prime_velocity) >=
                    CONFIG_KOBITOKEY_GESTUREPAD_FLICK_UNLOCK_SPEED &&
                abs(gesturepad_last_position - gesturepad_zone_pending_pos) >=
                    CONFIG_KOBITOKEY_GESTUREPAD_FLICK_UNLOCK_MIN_COUNTS) {
                LOG_INF("gesturepad: slide (%d counts/s) after hold; unlocking zone at %d",
                        (int)gesturepad_prime_velocity, gesturepad_zone_pending_pos);
                unlock_pos = gesturepad_zone_pending_pos;
                unlock_haptic = PAD_HAP_FLICK;
                gesturepad_zone_pending = false;
            } else if (t - gesturepad_zone_pending_ms >
                       CONFIG_KOBITOKEY_GESTUREPAD_FLICK_UNLOCK_WINDOW_MS) {
                /* はじかないまま時間が過ぎた: ゾーン決定を取り消して、数え直す。 */
                gesturepad_zone_pending = false;
                gesturepad_still_anchor = gesturepad_last_position;
                gesturepad_still_since_ms = t;
            }
        } else if (gesturepad_still_anchor < 0 ||
                   abs(gesturepad_last_position - gesturepad_still_anchor) >
                       CONFIG_KOBITOKEY_GESTUREPAD_HOLD_TOLERANCE) {
            gesturepad_still_anchor = gesturepad_last_position;
            gesturepad_still_since_ms = t;
        } else if (t - gesturepad_still_since_ms >= CONFIG_KOBITOKEY_GESTUREPAD_ZONE_HOLD_MS) {
            const int z = gesturepad_zone_for_position(gesturepad_still_anchor);

            if (gesturepad_zone_unlock[z] == GESTUREPAD_UNLOCK_HOLD) {
                /* hold: 長押しで解除。合図の振動が1発鳴る。 */
                LOG_INF("gesturepad: hold; unlocking zone at %d", gesturepad_still_anchor);
                unlock_pos = gesturepad_still_anchor;
                unlock_haptic = PAD_HAP_ZONE;
            } else {
                /* slide: ゾーンが決まった合図(ここからはじいていい)。 */
                gesturepad_zone_pending = true;
                gesturepad_zone_pending_pos = gesturepad_still_anchor;
                gesturepad_zone_pending_ms = t;
                LOG_INF("gesturepad: zone chosen at %d; slide to unlock",
                        gesturepad_still_anchor);
#if defined(CONFIG_KOBITOKEY_HAPTIC)
                kobitokey_haptic_effect(PAD_HAP_ZONE);
#endif
            }
        }

        if (unlock_pos >= 0) {
            /*
             * 押して話すゾーンを長押しだけで解除したら、そのまま話し始める
             * (振動は開始の1発だけ)。スライドで解除したときは、解除後に
             * 指を止めれば(PTT_HOLD_MS)話し始める。
             */
            const bool ptt_now =
                gesturepad_zone_mode[gesturepad_zone_for_position(unlock_pos)] ==
                    GESTUREPAD_MODE_PTT &&
                gesturepad_zone_unlock[gesturepad_zone_for_position(unlock_pos)] ==
                    GESTUREPAD_UNLOCK_HOLD;

            gesturepad_arm_at(unlock_pos, ptt_now ? 0 : unlock_haptic);
            if (ptt_now) {
                gesturepad_tap_anchor = unlock_pos;
                gesturepad_tap_fired = true;
                gesturepad_ptt_start();
            }
            /* 解除の動きは操作に数えず、今の位置からなぞり始める。 */
            gesturepad_prev_position = gesturepad_last_position;
            gesturepad_tick_cell =
                gesturepad_last_position / CONFIG_KOBITOKEY_GESTUREPAD_TICK_SPACING;
            gesturepad_flick_origin = gesturepad_last_position;
            gesturepad_hold_done = true;
            gesturepad_unlock_swallow = true;
            gesturepad_swallow_ref_pos = gesturepad_last_position;
            gesturepad_swallow_still_since_ms = t;
        }
    }

    if (gesturepad_armed) {
        /* 操作があるたびにロックまでの時間を数え直す(離したときも含む)。 */
        k_work_reschedule_for_queue(&gesturepad_workq, &gesturepad_lock_work,
                                    K_MSEC(CONFIG_KOBITOKEY_GESTUREPAD_LOCK_MS));
    }

    if (gesturepad_last_position < 0) {
        k_work_cancel_delayable(&gesturepad_arm_work);
        gesturepad_hold_anchor = -1;
        gesturepad_hold_done = false;
        gesturepad_primed = false;
        gesturepad_zone_pending = false;
    } else if (gesturepad_guard_over && gesturepad_primed && !gesturepad_hold_done &&
               (gesturepad_hold_anchor < 0 ||
                abs(gesturepad_last_position - gesturepad_hold_anchor) >
                    CONFIG_KOBITOKEY_GESTUREPAD_HOLD_TOLERANCE)) {
        /* 触れ始め、または押さえた位置から動いた: そこから数え直す。 */
        gesturepad_hold_anchor = gesturepad_last_position;
        k_work_reschedule_for_queue(&gesturepad_workq, &gesturepad_arm_work,
                                    K_MSEC(gp_hold_ms));
    }

    /* 解除中に触れ直したら、そこからがフリックの起点。 */
    if (gesturepad_armed && gesturepad_last_position >= 0 &&
        gesturepad_prev_position < 0) {
        gesturepad_flick_origin = gesturepad_last_position;
        gesturepad_flick_fired = false;
    }

    /* 解除のフリックの余韻: 指が止まるまで、操作として数えない。 */
    bool swallowing = false;

    if (gesturepad_unlock_swallow && gesturepad_last_position >= 0) {
        const int64_t ts = k_uptime_get();

        if (abs(gesturepad_last_position - gesturepad_swallow_ref_pos) >= 2) {
            gesturepad_swallow_ref_pos = gesturepad_last_position;
            gesturepad_swallow_still_since_ms = ts;
        } else if (ts - gesturepad_swallow_still_since_ms >=
                   CONFIG_KOBITOKEY_GESTUREPAD_UNLOCK_SETTLE_MS) {
            gesturepad_unlock_swallow = false;
        }

        if (gesturepad_unlock_swallow) {
            swallowing = true;
            /* 今の位置を、次の基準にする。 */
            gesturepad_tick_cell =
                gesturepad_last_position / CONFIG_KOBITOKEY_GESTUREPAD_TICK_SPACING;
            gesturepad_flick_origin = gesturepad_last_position;
            gesturepad_velocity = 0;
            gesturepad_volume_remainder = 0;
            gesturepad_scroll_remainder = 0;
        } else {
            gesturepad_flick_origin = gesturepad_last_position;
            gesturepad_flick_fired = false;
        }
    }

    /*
     * tap モードのゾーンで解除したあと: パッド全体が3つの選択肢に分かれている。
     * 選びたい場所で TAP_HOLD_MS 動かさずに押さえると、合図の振動が入って、
     * その場所の選択肢が入力される。入力したら、すぐロックに戻る。
     * 1回の触れで1回だけ。
     */
    if (gesturepad_armed && !swallowing && gesturepad_last_position >= 0 &&
        gesturepad_zone_mode[gesturepad_zone] == GESTUREPAD_MODE_TAP && !gesturepad_tap_fired) {
        const int64_t tt = k_uptime_get();

        if (gesturepad_tap_anchor < 0 ||
            abs(gesturepad_last_position - gesturepad_tap_anchor) >
                CONFIG_KOBITOKEY_GESTUREPAD_HOLD_TOLERANCE) {
            gesturepad_tap_anchor = gesturepad_last_position;
            gesturepad_tap_since_ms = tt;
        } else if (tt - gesturepad_tap_since_ms >= CONFIG_KOBITOKEY_GESTUREPAD_TAP_HOLD_MS) {
            const int idx = gesturepad_tap_index(gesturepad_tap_anchor);

            LOG_INF("gesturepad: choice %d at %d", idx + 1, gesturepad_tap_anchor);
            gesturepad_tap_fired = true;
#if defined(CONFIG_KOBITOKEY_HAPTIC)
            kobitokey_haptic_effect(PAD_HAP_ZONE);
#endif
            gesturepad_send_binding(idx);
            /* ロックには戻らない(続けて選べる。離してから8秒で、通常どおり閉じる)。 */
        }
    }

    /*
     * ptt モード(押して話す)のゾーンで解除したあと: パッド全体が1つのボタン。
     * どこでも PTT_HOLD_MS 動かさずに押さえると、話し始める。指を離したら終わる
     * (下の「離れた」の処理)。1回の触れで1回だけ。ロックには戻らない。
     */
    if (gesturepad_armed && !swallowing && gesturepad_last_position >= 0 &&
        gesturepad_zone_mode[gesturepad_zone] == GESTUREPAD_MODE_PTT && !gesturepad_tap_fired) {
        const int64_t tp = k_uptime_get();

        if (gesturepad_tap_anchor < 0 ||
            abs(gesturepad_last_position - gesturepad_tap_anchor) >
                CONFIG_KOBITOKEY_GESTUREPAD_HOLD_TOLERANCE) {
            gesturepad_tap_anchor = gesturepad_last_position;
            gesturepad_tap_since_ms = tp;
        } else if (tp - gesturepad_tap_since_ms >= CONFIG_KOBITOKEY_GESTUREPAD_PTT_HOLD_MS) {
            gesturepad_tap_fired = true;
            gesturepad_ptt_start();
        }
    }

    /*
     * cycle モードのゾーンで解除したあと: 素早くはじく(フリック)と、選択肢を順に
     * 切り替える(上へ=次、下へ=前。一周する)。どこではじいてもよい。1回の触れで
     * 1回だけ。ロックには戻らない。ダブルタップは反対側(gesturepad_send_tap)。
     */
#if GESTUREPAD_IS_CENTRAL
    if (gesturepad_armed && !swallowing && gesturepad_last_position >= 0 &&
        gesturepad_zone_mode[gesturepad_zone] == GESTUREPAD_MODE_CYCLE && !gesturepad_tap_fired &&
        abs(gesturepad_prime_velocity) >= CONFIG_KOBITOKEY_GESTUREPAD_FLICK_UNLOCK_SPEED &&
        abs(gesturepad_last_position - gesturepad_touch_start_pos) >=
            CONFIG_KOBITOKEY_GESTUREPAD_FLICK_UNLOCK_MIN_COUNTS) {
        const int z = gesturepad_zone;
        const int n = gesturepad_choice_count(z);
        const int moved = gesturepad_last_position - gesturepad_touch_start_pos;
        /* 位置が大きいほうが上(右手)。左右の基板は向きが逆に付くので、反転する。 */
        const bool up = IS_ENABLED(CONFIG_KOBITOKEY_GESTUREPAD_ZONE_REVERSED) ? (moved < 0)
                                                                              : (moved > 0);

        gesturepad_cycle_idx[z] = (gesturepad_cycle_idx[z] + (up ? 1 : n - 1)) % n;
        gesturepad_cycle_flipped[z] = false;

        const struct zmk_behavior_binding *binding =
            &gp_rb[z][gesturepad_cycle_idx[z]];

        LOG_INF("gesturepad: cycle %s -> %d (%d counts/s)", up ? "next" : "prev",
                gesturepad_cycle_idx[z] + 1, (int)gesturepad_prime_velocity);
        gesturepad_tap_fired = true;
#if defined(CONFIG_KOBITOKEY_HAPTIC)
        kobitokey_haptic_effect(PAD_HAP_FLICK);
#endif
        gesturepad_invoke(binding, true);
        k_msleep(CONFIG_KOBITOKEY_GESTUREPAD_KEY_HOLD_MS);
        gesturepad_invoke(binding, false);
    }
#endif

    if (gesturepad_armed && !swallowing && gesturepad_last_position >= 0 &&
        gesturepad_prev_position >= 0) {
        const int32_t delta = gesturepad_last_position - gesturepad_prev_position;

        {
            /* 速さ(カウント/秒)を、直近の値と平均して持つ。 */
            const int64_t t = k_uptime_get();
            const int64_t dt = t - gesturepad_last_sample_ms;

            if (dt > 0 && dt <= GESTUREPAD_FLIP_STALE_MS) {
                const int32_t inst = (int32_t)(delta * 1000 / dt);

                /*
                 * 直近の「速かった」ほうを重く見る。離す直前に指が少し
                 * 減速しても、はじいた勢いのほうを拾うため。速いときは
                 * そのまま採り、遅くなるときはゆっくり追従する。
                 */
                gesturepad_velocity = (abs(inst) > abs(gesturepad_velocity))
                                          ? inst
                                          : (gesturepad_velocity * 3 + inst) / 4;
            } else {
                gesturepad_velocity = 0;
            }
            gesturepad_last_sample_ms = t;
        }

        if (gesturepad_zone_mode[gesturepad_zone] == GESTUREPAD_MODE_TAP ||
            gesturepad_zone_mode[gesturepad_zone] == GESTUREPAD_MODE_CYCLE ||
            gesturepad_zone_mode[gesturepad_zone] == GESTUREPAD_MODE_PTT) {
            /* 選択肢・押して話すのゾーンは、なぞる操作を持たない(上で扱う)。 */
        } else if (gesturepad_zone_mode[gesturepad_zone] == GESTUREPAD_MODE_FLICK) {
            const int moved = gesturepad_last_position - gesturepad_flick_origin;

            if (!gesturepad_flick_fired && gesturepad_flick_origin >= 0 &&
                abs(moved) >= CONFIG_KOBITOKEY_GESTUREPAD_FLICK_DISTANCE) {
                gesturepad_flick_fired = true;
                gesturepad_send_step(moved > 0);
#if defined(CONFIG_KOBITOKEY_HAPTIC)
                kobitokey_haptic_effect(PAD_HAP_FLICK);
#endif
            }
        } else if (gesturepad_zone_mode[gesturepad_zone] == GESTUREPAD_MODE_SCROLL) {
            if (delta != 0) {
                gesturepad_scroll_by_distance(delta);
            }
        } else if (delta != 0) {
#if defined(CONFIG_KOBITOKEY_HAPTIC)
            /*
             * 鳴らすのは目盛りの境界をまたいだときだけ。エフェクトは
             * トラックボールのスクロール用(CONFIG_KOBITOKEY_HAPTIC_EFFECT)とは
             * 別に、専用の CONFIG_KOBITOKEY_GESTUREPAD_HAPTIC_EFFECT を使う。
             * 最短間隔(HAPTIC_COOLDOWN_MS)は kobitokey_haptic_effect() 経由で
             * 他の振動と共有される(意図的な仕様、kobitokey_haptic.c 参照)。
             */
            const int cell =
                gesturepad_last_position / CONFIG_KOBITOKEY_GESTUREPAD_TICK_SPACING;

            if (gesturepad_tick_cell >= 0 && cell != gesturepad_tick_cell) {
                kobitokey_haptic_effect(PAD_HAP_TICK);
            }
            gesturepad_tick_cell = cell;
#endif
            gesturepad_volume_by_distance(delta);
        }
    }

    /*
     * 触れている間は、通知が来なくても読み続ける。眠りから起きた直後は、離した
     * ときの通知が出ないことがあり、タップの最中に読みに行かないと、離したのを
     * 見逃して「1.5秒押さえた」扱いになる(実機のログで、1発目のタップが
     * 空振りした原因)。
     */
    if (gesturepad_last_position >= 0) {
        k_work_reschedule_for_queue(&gesturepad_workq, &gesturepad_read_work,
                                    K_MSEC(GESTUREPAD_HOLD_POLL_MS));
    }

    /* タッチが離れたら基準を捨てる。次に触れた場所がどこであれ、
     * リフトオフ前の位置との差分をいきなり大きな1発として鳴らさない
     * ため。ノッチの余りも同じ理由で捨てる ── 前回のタッチの端数を
     * 次のタッチに持ち越さない。 */
    gesturepad_prev_position = gesturepad_last_position;
    if (gesturepad_last_position < 0) {
        /* 押して話している指が離れた: 音声入力を終わらせる。 */
        gesturepad_ptt_stop("release");
        gesturepad_volume_remainder = 0;
        gesturepad_scroll_remainder = 0;
        gesturepad_tick_cell = -1;
        gesturepad_flick_origin = -1;
        gesturepad_flick_fired = false;
        gesturepad_unlock_swallow = false;
        gesturepad_tap_fired = false;
        gesturepad_tap_anchor = -1;
    }
}

/*
 * チップの設定領域のCRC。CRC-16/CCITT-FALSE(多項式 0x1021、初期値 0xFFFF、
 * ビット反転なし、最終XORなし)を、0x00-0x7D の126バイトにかける。
 * 工場出荷の設定を実機から読み出して、保存されているCRC(0x5903)と一致する
 * ことを確かめてある。
 */
static uint16_t gesturepad_config_crc(const uint8_t *cfg)
{
    uint16_t crc = 0xffff;

    for (int i = 0; i < 126; i++) {
        crc ^= (uint16_t)cfg[i] << 8;
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
        }
    }

    return crc;
}

/* I2C。眠っているチップは最初のアクセスにNACKを返すので、ACKが来るまでやり直す。 */
static int gesturepad_read_retry(uint8_t reg, uint8_t *buf, size_t len)
{
    int ret = -EIO;

    for (int i = 0; i <= GESTUREPAD_READ_RETRY_MAX && ret != 0; i++) {
        ret = i2c_burst_read_dt(&gesturepad_i2c, reg, buf, len);
        if (ret != 0) {
            k_msleep(GESTUREPAD_READ_RETRY_MS);
        }
    }

    return ret;
}

static int gesturepad_write_retry(uint8_t reg, const uint8_t *buf, size_t len)
{
    int ret = -EIO;

    for (int i = 0; i <= GESTUREPAD_READ_RETRY_MAX && ret != 0; i++) {
        ret = i2c_burst_write_dt(&gesturepad_i2c, reg, buf, len);
        if (ret != 0) {
            k_msleep(GESTUREPAD_READ_RETRY_MS);
        }
    }

    return ret;
}

/*
 * V170: 動作確認の「電極の見張り」。
 *
 * ユーザー「パッドのロックを解除しないと確認できないのはどうかと思う。パッド基板との接点は5つだから、
 * そのどれが反応してないかを確認できるようにして欲しい」。
 * 設定ページが見張りを頼んでいる間だけ(5秒、頼み直しで延びる)、ロックとは関係なく、チップの
 * センサーごとの差分カウント(DIFFERENCE_COUNT、16個)を GP_WATCH_POLL_MS ごとに読み、しきい値を
 * 超えているセンサーをビットにして知らせる。スライダーの5本(SLD10〜14、ピン 9〜13)は CS の番号を
 * 持たないピンで、CS0〜5・CS11〜15 の間のセンサー 6〜10 にあたる(データシートのピン表)。番号の
 * 読み違いに備えて、16個ぜんぶを送り、どのビットを電極とみなすかはページが決める。
 *   右手(親機): kobitokey_watch_pad_mask() で USB へ直接
 *   左手: 変わったビットを、押した/離した位置 GP_WATCH_FIRST_POSITION + 番号 として右手へ
 *         (左右の間は位置しか通らない。右手の gesturepad_left_listener が飲み込み、キーにはならない)
 * 頼まれていないときは何もしない。チップが無い・眠っているときは1回読んで、だめならその回は休む。
 */
static bool gp_q_ready; /* 下で定義(同じ物) */
#define GP_WATCH_POLL_MS 60
#define GP_WATCH_KEEP_MS 5000
#define GP_WATCH_DIFF_ON 64
static atomic_t gp_watch_until;
static uint16_t gp_watch_mask; /* gesturepad_workq の上だけで触る */
static void gp_watch_work_fn(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(gp_watch_work, gp_watch_work_fn);

static bool gp_watching(void)
{
    const uint32_t u = (uint32_t)atomic_get(&gp_watch_until);

    return u && (int32_t)(u - k_uptime_get_32()) > 0;
}

void kobitokey_pad_watch(bool on)
{
    atomic_set(&gp_watch_until, on ? (atomic_val_t)(k_uptime_get_32() + GP_WATCH_KEEP_MS) : 0);
    if (gp_q_ready) {
        k_work_reschedule_for_queue(&gesturepad_workq, &gp_watch_work, K_NO_WAIT);
    }
}

static void gp_watch_work_fn(struct k_work *work)
{
    ARG_UNUSED(work);
    const bool on = gp_watching();
    uint16_t mask = 0;

    if (on) {
        uint8_t raw[32];

        if (i2c_burst_read_dt(&gesturepad_i2c, REG_DIFFERENCE_COUNT, raw, sizeof(raw)) != 0 &&
            (k_msleep(GESTUREPAD_READ_RETRY_MS),
             i2c_burst_read_dt(&gesturepad_i2c, REG_DIFFERENCE_COUNT, raw, sizeof(raw))) != 0) {
            mask = gp_watch_mask; /* 読めなかった回は前のまま */
        } else {
            for (int i = 0; i < 16; i++) {
                const int16_t v = (int16_t)((uint16_t)raw[i * 2] | ((uint16_t)raw[i * 2 + 1] << 8));

                if (v >= GP_WATCH_DIFF_ON) {
                    mask |= BIT(i);
                }
            }
        }
    }

    if (mask != gp_watch_mask) {
#if GESTUREPAD_IS_CENTRAL
        gp_watch_mask = mask;
#if IS_ENABLED(CONFIG_KOBITOKEY_WATCH)
        kobitokey_watch_pad_mask(0, mask);
#endif
#else
        const uint16_t changed = mask ^ gp_watch_mask;

        gp_watch_mask = mask;
        for (int i = 0; i < 16; i++) {
            if (changed & BIT(i)) {
                raise_zmk_position_state_changed((struct zmk_position_state_changed){
                    .source = ZMK_POSITION_STATE_CHANGE_SOURCE_LOCAL,
                    .position = KOBITOKEY_PAD_WATCH_FIRST_POSITION + i,
                    .state = (mask & BIT(i)) != 0,
                    .timestamp = k_uptime_get(),
                });
            }
        }
#endif
    }

    if (on) {
        k_work_reschedule_for_queue(&gesturepad_workq, &gp_watch_work, K_MSEC(GP_WATCH_POLL_MS));
    }
}

/*
 * チップの設定を、不揮発メモリへ保存して反映する(スライダーの指のしきい値)。
 *
 * 設定領域へのRAM書き込みは、保存してリセットするまで、チップの動作に効かない
 * (データシート)。以前、起動のたびに休止の設定をRAMへ書いていたが、実際には
 * 何も効いていなかった。
 *
 * 実機のログで、チップは最高感度のまま、スライダーの指のしきい値が128で、
 * 指を離しても生の信号が上限に張り付いて「触れている」と判定され続けて、
 * 最初の「タップ→長押し」が空振りした。しきい値を上げて、離れが早く検出
 * されるようにする。
 *
 * 安全策:
 *   - 家族IDが CY8CMBR3xxx(0x9A)でなければ何もしない。
 *   - しきい値がすでに目標値なら何もしない(書き込みは1回だけ)。
 *   - 今の設定とそのCRCが整合しているときだけ進める(想定外の設定は触らない)。
 *   - 保存はチップがCRCを検証し、合わなければ保存しない。保存の途中で電源が
 *     切れても、直前の有効な設定に戻る(データシート)。
 */
static void gesturepad_ensure_chip_config(void)
{
    const uint8_t target = CONFIG_KOBITOKEY_GESTUREPAD_CHIP_SLIDER_THRESHOLD;
    uint8_t cfg[0x80];
    uint8_t family = 0;

    if (gesturepad_read_retry(REG_FAMILY_ID, &family, 1) != 0 || family != 0x9a) {
        LOG_WRN("gesturepad: config skipped: family id 0x%02x", family);
        return;
    }

    for (int base = 0; base < 0x80; base += 16) {
        if (gesturepad_read_retry(base, &cfg[base], 16) != 0) {
            LOG_WRN("gesturepad: config skipped: read failed at 0x%02x", base);
            return;
        }
    }

    const uint16_t stored = (uint16_t)cfg[REG_CONFIG_CRC] | ((uint16_t)cfg[REG_CONFIG_CRC + 1] << 8);
    const uint16_t calc = gesturepad_config_crc(cfg);

    if (cfg[REG_SLIDER1_THRESHOLD] == target) {
        LOG_INF("gesturepad: chip slider threshold already %d", target);
        return;
    }

    if (calc != stored) {
        LOG_WRN("gesturepad: config skipped: crc mismatch (stored 0x%04x, calc 0x%04x)",
                stored, calc);
        return;
    }

    LOG_INF("gesturepad: saving slider threshold %d -> %d (crc 0x%04x)",
            cfg[REG_SLIDER1_THRESHOLD], target, stored);

    cfg[REG_SLIDER1_THRESHOLD] = target;

    const uint16_t crc = gesturepad_config_crc(cfg);
    const uint8_t crc_bytes[2] = {(uint8_t)(crc & 0xff), (uint8_t)(crc >> 8)};
    uint8_t err = 0xee;
    int ret = gesturepad_write_retry(REG_SLIDER1_THRESHOLD, &cfg[REG_SLIDER1_THRESHOLD], 1);

    if (ret == 0) {
        ret = gesturepad_write_retry(REG_CONFIG_CRC, crc_bytes, sizeof(crc_bytes));
    }
    if (ret == 0) {
        const uint8_t cmd = CTRL_CMD_SAVE_CHECK_CRC;

        ret = gesturepad_write_retry(REG_CTRL_CMD, &cmd, 1);
    }
    if (ret != 0) {
        LOG_WRN("gesturepad: config write failed (%d)", ret);
        return;
    }

    /* 保存には約220msかかり、その間チップはNACKを返す。 */
    k_msleep(400);
    ret = gesturepad_read_retry(REG_CTRL_CMD_ERR, &err, 1);
    LOG_INF("gesturepad: save result err=0x%02x (%d)", err, ret);

    if (ret != 0 || err != 0) {
        LOG_WRN("gesturepad: save failed; keeping the previous configuration");
        return;
    }

    /* 保存できたので、リセットして反映する。 */
    const uint8_t reset = CTRL_CMD_SW_RESET;

    (void)i2c_burst_write_dt(&gesturepad_i2c, REG_CTRL_CMD, &reset, 1);
    k_msleep(400);

    uint8_t check = 0;

    ret = gesturepad_read_retry(REG_SLIDER1_THRESHOLD, &check, 1);
    LOG_INF("gesturepad: slider threshold after reset = %d (%d)", check, ret);
}

static void gesturepad_boot_work_handler(struct k_work *work)
{
    ARG_UNUSED(work);

    if (gesturepad_guard_over) {
        return;
    }

    if (!gesturepad_boot_recal_done && !gesturepad_config_checked) {
        gesturepad_config_checked = true;
        gesturepad_ensure_chip_config();
    }

    /* 2回目(リセット後の待ちが済んだ): 解除を受け付けるようにする。 */
    if (gesturepad_boot_recal_done) {
        gesturepad_guard_over = true;
        LOG_INF("gesturepad: boot guard over");
        return;
    }

    uint8_t raw_position = GESTUREPAD_NO_TOUCH;
    int ret = -EIO;

    /* 眠っているチップは最初のアクセスに応えないので、やり直す。 */
    for (int i = 0; i <= GESTUREPAD_READ_RETRY_MAX && ret != 0; i++) {
        ret = gesturepad_read_u8(REG_SLIDER1_POSITION, &raw_position);
        if (ret != 0) {
            k_msleep(GESTUREPAD_READ_RETRY_MS);
        }
    }

    if (ret == 0 && raw_position != GESTUREPAD_NO_TOUCH) {
        /* 触れている: 基準は壊さず、この指を離すまで長押しを数えない。 */
        LOG_INF("gesturepad: touched at boot; waiting for lift-off");
        gesturepad_hold_done = true;
        gesturepad_guard_over = true;
        return;
    }

#if defined(CONFIG_KOBITOKEY_GESTUREPAD_BOOT_RECAL)
    if (ret == 0) {
        LOG_INF("gesturepad: recalibrating (no touch at boot)");
        /* リセット中はNACKが返ることがあるが、構わない(実行はされる)。 */
        (void)i2c_reg_write_byte_dt(&gesturepad_i2c, REG_CTRL_CMD, CTRL_CMD_SW_RESET);
        k_work_reschedule_for_queue(&gesturepad_workq, &gesturepad_boot_work,
                                    K_MSEC(CONFIG_KOBITOKEY_GESTUREPAD_RECAL_SETTLE_MS));
        gesturepad_boot_recal_done = true;
        return;
    }
#endif

    if (ret == 0) {
    }

    gesturepad_guard_over = true;
    LOG_INF("gesturepad: boot guard over");
}

static void gesturepad_hi_interrupt_handler(
    const struct device *port,
    struct gpio_callback *callback,
    gpio_port_pins_t pins)
{
    ARG_UNUSED(port);
    ARG_UNUSED(callback);
    ARG_UNUSED(pins);

    if (gesturepad_last_position < 0) {
        gesturepad_hi_pending = true;
    }

    /*
     * 割り込みそのものからは絶対にI2Cを叩かない(haptic と同じ理由 ──
     * バスが詰まった時の巻き添えを割り込みコンテキストから起こさない)。
     * 専用ワークキューに逃がして、そこでだけI2Cを触る。
     */
    k_work_reschedule_for_queue(&gesturepad_workq, &gesturepad_read_work,
                                K_MSEC(GESTUREPAD_DEBOUNCE_MS));
}

/* ---------- 設定ページから(kobitokey_connect.c の PAD / PAD_SET) ----------
 *
 * 区画の数・動き方・解除のしかた・色・数字(目盛り・長押し・タップ)と、右手が
 * 出すキーを、動かしながら変えて覚える。左手の区画のキーは右手が引き当てる
 * ので右手が持ち、左手には動き方・色・数字だけを渡す(kobitokey_peer.h)。
 *
 * 区画のキーがキーマップのその区画と同じなら「キーマップのまま」(own = 0)と
 * して、tap の4〜5個目やダブルタップ用(double-bindings)もそのまま使う。
 */
#include <zephyr/settings/settings.h>
#include <zephyr/sys/byteorder.h>
#include <kobitokey_pad.h>
#include <kobitokey_peer.h>
#if IS_ENABLED(CONFIG_KOBITOKEY_PREFS)
#include <kobitokey_prefs.h>
#endif

#define GP_KEYS GESTUREPAD_BINDINGS_PER_ZONE

/* 1区画を1バイトに: 動き方(3bit)・解除(1bit)・色(3bit)。 */
#define GP_PACK(m, u, c) ((uint8_t)(((m) & 7) | ((u) & 1) << 3 | ((c) & 7) << 4))
#define GP_MODE(b) ((b) & 7)
#define GP_UNLOCK(b) (((b) >> 3) & 1)
#define GP_COLOR(b) (((b) >> 4) & 7)

/* 左手へ渡す形: 数・区画×5・目盛り・長押し(2)・タップ(2)・ダブルタップ(2)。 */
#define GP_LAYOUT_BYTES (1 + GESTUREPAD_ZONE_MAX + 1 + 6)
BUILD_ASSERT(GP_LAYOUT_BYTES <= KC_PEER_BYTES, "the pad layout must fit one peer message");

static bool gp_q_ready;

static uint16_t gp_clamp(uint32_t v, uint32_t lo, uint32_t hi) { return (uint16_t)CLAMP(v, lo, hi); }

/* この半身の区画を入れ替える(gesturepad_workq の上で)。開いていたら閉じる。 */
static void gp_layout_apply(const uint8_t *l) {
    gp_count = CLAMP(l[0], 1, GESTUREPAD_ZONE_MAX);
    for (int i = 0; i < GESTUREPAD_ZONE_MAX; i++) {
        gesturepad_zone_mode[i] = MIN(GP_MODE(l[1 + i]), GESTUREPAD_MODE_PTT);
        gesturepad_zone_unlock[i] = GP_UNLOCK(l[1 + i]);
        gesturepad_zone_color_setting[i] = GP_COLOR(l[1 + i]);
    }
    const uint8_t *t = l + 1 + GESTUREPAD_ZONE_MAX;
    gp_notch = gp_clamp(t[0], 2, 60);
    gp_hold_ms = gp_clamp(sys_get_le16(t + 1), 100, 5000);
    gp_tap_ms = gp_clamp(sys_get_le16(t + 3), 50, 1000);
    gp_dtap_ms = gp_clamp(sys_get_le16(t + 5), 100, 1000);
    if (gesturepad_zone >= gp_count) {
        gesturepad_zone = 0;
    }
    if (gesturepad_armed) {
        gesturepad_lock_forced = true;
        k_work_reschedule_for_queue(&gesturepad_workq, &gesturepad_lock_work, K_NO_WAIT);
    }
}

/* この半身の、キーマップに書いた区画の形。 */
static void gp_layout_default(uint8_t *l) {
    memset(l, 0, GP_LAYOUT_BYTES);
    l[0] = GESTUREPAD_ZONE_COUNT;
    for (int i = 0; i < GESTUREPAD_ZONE_COUNT; i++) {
        l[1 + i] = GP_PACK(gp_def_mode[i], gp_def_unlock[i], gp_def_color[i]);
    }
    uint8_t *t = l + 1 + GESTUREPAD_ZONE_MAX;
    t[0] = CONFIG_KOBITOKEY_GESTUREPAD_VOLUME_NOTCH;
    sys_put_le16(CONFIG_KOBITOKEY_GESTUREPAD_HOLD_MS, t + 1);
    sys_put_le16(CONFIG_KOBITOKEY_GESTUREPAD_TAP_MS, t + 3);
    sys_put_le16(CONFIG_KOBITOKEY_GESTUREPAD_DOUBLE_TAP_MS, t + 5);
}

static uint32_t gp_fnv(const void *p, size_t n) {
    const uint8_t *b = p;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) {
        h = (h ^ b[i]) * 16777619u;
    }
    return h;
}

#if GESTUREPAD_IS_CENTRAL

struct gp_key {
    uint16_t lid;
    uint32_t p1;
    uint32_t p2;
} __packed;

struct gp_zone {
    uint8_t mode, unlock, color, own;
    struct gp_key k[GP_KEYS];
} __packed;

struct gp_side {
    uint8_t count, notch;
    uint16_t hold, tap, dtap;
    struct gp_zone z[GESTUREPAD_ZONE_MAX];
} __packed;

static struct gp_side gp_def[2], gp_live[2], gp_saved[2];
static bool gp_defs_done, gp_loaded;

/*
 * V138(ユーザー「レイヤーごとのパッド」): レイヤーごとのパッドの枠。lp1 はレイヤー+1
 * (0 は空き)。区画のキーはいつも自分で持つ(own = 1)。目盛り・長押し・タップは全体の値。
 */
#define GP_LSLOTS KOBITOKEY_PAD_LAYER_SLOTS
struct gp_lslot {
    uint8_t lp1, side, count;
    struct gp_zone z[GESTUREPAD_ZONE_MAX];
} __packed;
static struct gp_lslot gp_ls[GP_LSLOTS], gp_ls_saved[GP_LSLOTS], gp_ls_stage[GP_LSLOTS];
static struct gp_lslot gp_ls_loaded_v[GP_LSLOTS];
static bool gp_ls_staging[GP_LSLOTS], gp_ls_loaded_found;
static bool gp_lov_force; /* 左手へ、今のレイヤーのパッドを送り直す */
static struct gp_side gp_loaded_v[2];
static bool gp_loaded_v_found;
static uint32_t gp_loaded_fp;
static bool gp_loaded_fp_found;

static uint16_t gp_lid_of(const struct zmk_behavior_binding *b) {
    return zmk_behavior_get_local_id(b->behavior_dev ? b->behavior_dev : "none");
}

/* キーマップに書いた区画(side 0 右、1 左)の i 番目の、j 番目のキー。無ければ空。 */
static const struct zmk_behavior_binding *gp_dt_key(int side, int i, int j) {
    static const struct zmk_behavior_binding empty = {0};
    if (side == 0) {
        if (i >= GESTUREPAD_ZONE_COUNT || j >= gesturepad_right_count[i]) {
            return &empty;
        }
        return &gesturepad_right_bindings[gesturepad_right_offset(i) + j];
    }
    if (i >= (int)GP_LEFT_DT_COUNT) {
        return &empty;
    }
    return &gesturepad_left_bindings[i * GP_KEYS + j];
}

static int gp_dt_count(int side) { return side == 0 ? GESTUREPAD_ZONE_COUNT : GP_LEFT_DT_COUNT; }

static void gp_make_defs(void) {
    if (gp_defs_done) {
        return;
    }
    gp_defs_done = true;
    memset(gp_def, 0, sizeof(gp_def));
    for (int s = 0; s < 2; s++) {
        struct gp_side *d = &gp_def[s];
        d->count = gp_dt_count(s);
        d->notch = CONFIG_KOBITOKEY_GESTUREPAD_VOLUME_NOTCH;
        d->hold = CONFIG_KOBITOKEY_GESTUREPAD_HOLD_MS;
        d->tap = CONFIG_KOBITOKEY_GESTUREPAD_TAP_MS;
        d->dtap = CONFIG_KOBITOKEY_GESTUREPAD_DOUBLE_TAP_MS;
        for (int i = 0; i < d->count; i++) {
            struct gp_zone *z = &d->z[i];
            z->mode = s == 0 ? gp_def_mode[i] : gesturepad_left_zone_mode[i];
            z->unlock = s == 0 ? gp_def_unlock[i] : gesturepad_left_zone_unlock[i];
            z->color = s == 0 ? gp_def_color[i] : gesturepad_left_zone_color[i];
            if (z->color == 0) {
                z->color = gesturepad_zone_color_default[i]; /* 書いていなければ上から緑・黄・赤… */
            }
            for (int j = 0; j < GP_KEYS; j++) {
                const struct zmk_behavior_binding *b = gp_dt_key(s, i, j);
                z->k[j] = (struct gp_key){.lid = gp_lid_of(b), .p1 = b->param1, .p2 = b->param2};
            }
        }
    }
}

/*
 * V145: レイヤーごとのパッドの最初の値(キーマップの gesture_layers)。子ノード1つが1枠(1区画)。
 * ページで保存した値(kcpad/l)があれば、そちらが優先。「最初の値に戻す」でここへ戻る。
 */
#if DT_NODE_EXISTS(DT_NODELABEL(gesture_layers))
struct gp_ldef {
    uint8_t layer, side, mode, unlock, color;
    struct zmk_behavior_binding b[GP_KEYS];
};
#define GP_LDEF_ONE(node)                                                                          \
    BUILD_ASSERT(DT_PROP_LEN(node, bindings) == GP_KEYS,                                           \
                 "gesture_layers の bindings は「上げ」「下げ」「ダブルタップ」の3つ");           \
    BUILD_ASSERT(DT_PROP(node, layer) >= 1, "gesture_layers の layer は 1 から");
DT_FOREACH_CHILD_STATUS_OKAY(DT_NODELABEL(gesture_layers), GP_LDEF_ONE)
#define GP_LDEF(node)                                                                              \
    {.layer = DT_PROP(node, layer),                                                                \
     .side = DT_ENUM_IDX_OR(node, side, 0),                                                        \
     .mode = GESTUREPAD_ZONE_MODE(node),                                                           \
     .unlock = GESTUREPAD_ZONE_UNLOCK(node),                                                       \
     .color = GESTUREPAD_ZONE_COLOR(node),                                                         \
     .b = {LISTIFY(DT_PROP_LEN(node, bindings), ZMK_KEYMAP_EXTRACT_BINDING, (, ), node)}},
static const struct gp_ldef gp_ldefs[] = {
    DT_FOREACH_CHILD_STATUS_OKAY(DT_NODELABEL(gesture_layers), GP_LDEF)};
BUILD_ASSERT(ARRAY_SIZE(gp_ldefs) <= GP_LSLOTS, "gesture_layers は6つまで");
#endif

static void gp_layer_defaults(void) {
    memset(gp_ls, 0, sizeof(gp_ls));
#if DT_NODE_EXISTS(DT_NODELABEL(gesture_layers))
    for (int i = 0; i < (int)ARRAY_SIZE(gp_ldefs) && i < GP_LSLOTS; i++) {
        const struct gp_ldef *d = &gp_ldefs[i];
        struct gp_lslot *g = &gp_ls[i];
        g->lp1 = d->layer + 1;
        g->side = d->side;
        g->count = 1;
        struct gp_zone *z = &g->z[0];
        z->mode = d->mode;
        z->unlock = d->unlock;
        z->color = d->color != 0 ? d->color : gesturepad_zone_color_default[0];
        z->own = 1;
        for (int j = 0; j < GP_KEYS; j++) {
            z->k[j] = (struct gp_key){.lid = gp_lid_of(&d->b[j]), .p1 = d->b[j].param1, .p2 = d->b[j].param2};
        }
    }
#endif
}

static void gp_use_defaults(void) {
    gp_make_defs();
    gp_live[0] = gp_saved[0] = gp_def[0];
    gp_live[1] = gp_saved[1] = gp_def[1];
    gp_layer_defaults();
    memcpy(gp_ls_saved, gp_ls, sizeof(gp_ls_saved));
    memset(gp_ls_staging, 0, sizeof(gp_ls_staging));
}

static void gp_ensure(void) {
    if (!gp_loaded) {
        gp_use_defaults();
        gp_loaded = true;
    }
}

static void gp_resolve(struct zmk_behavior_binding *out, const struct gp_key *k) {
    const char *name = zmk_behavior_find_behavior_name_from_local_id(k->lid);
    *out = (struct zmk_behavior_binding){.behavior_dev = name, .param1 = k->p1, .param2 = k->p2};
}

static void gp_side_layout(const struct gp_side *g, uint8_t *l) {
    memset(l, 0, GP_LAYOUT_BYTES);
    l[0] = g->count;
    for (int i = 0; i < g->count; i++) {
        l[1 + i] = GP_PACK(g->z[i].mode, g->z[i].unlock, g->z[i].color);
    }
    uint8_t *t = l + 1 + GESTUREPAD_ZONE_MAX;
    t[0] = g->notch;
    sys_put_le16(g->hold, t + 1);
    sys_put_le16(g->tap, t + 3);
    sys_put_le16(g->dtap, t + 5);
}

/* V138: いま効いているレイヤーから下へ探して、最初に枠があったもの。無ければ -1。 */
static int gp_layer_slot(int side) {
    for (int l = ZMK_KEYMAP_LAYERS_LEN - 1; l > 0; l--) {
        if (!zmk_keymap_layer_active(l)) {
            continue;
        }
        for (int s = 0; s < GP_LSLOTS; s++) {
            if (gp_ls[s].lp1 == l + 1 && gp_ls[s].side == side) {
                return s;
            }
        }
    }
    return -1;
}

/* その半身でいま使うパッド(全体のパッドに、レイヤーの枠の区画を重ねたもの)。 */
static void gp_eff(int side, struct gp_side *out) {
    *out = gp_live[side];
    const int s = gp_layer_slot(side);
    if (s >= 0) {
        out->count = gp_ls[s].count;
        memcpy(out->z, gp_ls[s].z, sizeof(out->z));
    }
}

/* gp_live(とレイヤーの枠)を、右手の区画・右手のキー・左手のキーに入れる。 */
static void gp_apply_fn(struct k_work *work) {
    gp_ensure();
    static struct gp_side eff_r, eff_l;
    gp_eff(0, &eff_r);
    gp_eff(1, &eff_l);

    /* 区画の形が変わったときだけ入れ替える(開いていたら閉じる)。キーだけの違いなら開いたまま。 */
    static uint8_t cur_rl[GP_LAYOUT_BYTES];
    static bool cur_rl_ok;
    uint8_t l[GP_LAYOUT_BYTES];
    gp_side_layout(&eff_r, l);
    gp_free = gp_layer_slot(0) >= 0 && eff_r.count == 1;
    if (!cur_rl_ok || memcmp(cur_rl, l, sizeof(l)) != 0) {
        gp_layout_apply(l);
        memcpy(cur_rl, l, sizeof(l));
        cur_rl_ok = true;
    }

    const struct gp_side *r = &eff_r;
    for (int i = 0; i < GESTUREPAD_ZONE_MAX; i++) {
        memset(gp_rb[i], 0, sizeof(gp_rb[i]));
        memset(gp_rd[i], 0, sizeof(gp_rd[i]));
        gp_rn[i] = 0;
        if (i >= r->count) {
            continue;
        }
        if (!r->z[i].own && i < GESTUREPAD_ZONE_COUNT) {
            const int off = gesturepad_right_offset(i);
            gp_rn[i] = MIN(gesturepad_right_count[i], GP_CHOICES);
            for (int j = 0; j < gp_rn[i]; j++) {
                gp_rb[i][j] = gesturepad_right_bindings[off + j];
                gp_rd[i][j] = gesturepad_right_doubles[off + j];
            }
        } else {
            gp_rn[i] = GP_KEYS;
            for (int j = 0; j < GP_KEYS; j++) {
                gp_resolve(&gp_rb[i][j], &r->z[i].k[j]);
            }
        }
        if (gesturepad_cycle_idx[i] >= gp_rn[i]) {
            gesturepad_cycle_idx[i] = 0;
            gesturepad_cycle_flipped[i] = false;
        }
    }

    const struct gp_side *lf = &eff_l;
    for (int i = 0; i < GESTUREPAD_ZONE_MAX; i++) {
        gp_lmode[i] = i < lf->count ? lf->z[i].mode : 0;
        for (int j = 0; j < GP_KEYS; j++) {
            if (i < lf->count && lf->z[i].own) {
                gp_resolve(&gp_lb[i][j], &lf->z[i].k[j]);
            } else {
                gp_lb[i][j] = *gp_dt_key(1, i, j);
            }
        }
    }
    gp_lcount = lf->count;

    /* 左手へ: レイヤーの枠があればその区画、無ければ「全体のまま」。変わったときだけ送る。 */
    static uint8_t sent[KC_PEER_BYTES];
    static bool sent_ok;
    uint8_t w[KC_PEER_BYTES] = {0};
    if (gp_layer_slot(1) >= 0) {
        w[0] = 1;
        gp_side_layout(lf, w + 1);
    }
    if (gp_lov_force || !sent_ok || memcmp(sent, w, sizeof(w)) != 0) {
        kobitokey_peer_send(KC_PEER_PADL, 0, w);
        memcpy(sent, w, sizeof(w));
        sent_ok = true;
        gp_lov_force = false;
    }
}
static K_WORK_DEFINE(gp_apply_work, gp_apply_fn);

static void gp_apply(void) {
    if (gp_q_ready) {
        k_work_submit_to_queue(&gesturepad_workq, &gp_apply_work);
    } else {
        gp_apply_fn(NULL);
    }
}

int kobitokey_pad_read(int side, uint8_t *out, size_t max) {
    if (side < 0 || side > 1) {
        return -EINVAL;
    }
    gp_ensure();
    const struct gp_side *g = &gp_live[side];
    uint8_t *p = out;
    if (max < 8) {
        return -ENOMEM;
    }
    *p++ = g->count;
    *p++ = g->notch;
    sys_put_le16(g->hold, p);
    sys_put_le16(g->tap, p + 2);
    sys_put_le16(g->dtap, p + 4);
    p += 6;
    for (int i = 0; i < g->count; i++) {
        const struct gp_zone *z = &g->z[i];
        const bool dt = !z->own && i < gp_dt_count(side);
        const int n = dt && side == 0 ? MIN(gesturepad_right_count[i], GP_CHOICES) : GP_KEYS;
        if (p + 4 + n * 10 > out + max) {
            return -ENOMEM;
        }
        *p++ = z->mode;
        *p++ = z->unlock;
        *p++ = z->color;
        *p++ = n;
        for (int j = 0; j < n; j++) {
            struct gp_key k = z->k[MIN(j, GP_KEYS - 1)];
            if (dt) {
                const struct zmk_behavior_binding *b = gp_dt_key(side, i, j);
                k = (struct gp_key){.lid = gp_lid_of(b), .p1 = b->param1, .p2 = b->param2};
            }
            sys_put_le16(k.lid, p);
            sys_put_le32(k.p1, p + 2);
            sys_put_le32(k.p2, p + 6);
            p += 10;
        }
    }
    return p - out;
}

/* 1区画: mode, unlock, colour, 3 x (local id(2), p1(4), p2(4))。 */
#define GP_ZONE_WIRE (3 + GP_KEYS * 10)
static struct gp_side gp_stage[2];
static bool gp_staging[2];

static int gp_parse_zone(int side, int i, const uint8_t *q, struct gp_zone *z, bool slot) {
    if (q[0] > GESTUREPAD_MODE_PTT || q[1] > 1 || q[2] > 7) {
        return -EINVAL;
    }
    z->mode = q[0];
    z->unlock = q[1];
    z->color = q[2];
    q += 3;
    bool same = !slot && i < gp_dt_count(side);
    for (int j = 0; j < GP_KEYS; j++) {
        struct gp_key k = {.lid = sys_get_le16(q), .p1 = sys_get_le32(q + 2), .p2 = sys_get_le32(q + 6)};
        q += 10;
        if (!zmk_behavior_find_behavior_name_from_local_id(k.lid)) {
            return -ENOENT;
        }
        z->k[j] = k;
        if (same) {
            const struct zmk_behavior_binding *b = gp_dt_key(side, i, j);
            same = gp_lid_of(b) == k.lid && b->param1 == k.p1 && b->param2 == k.p2;
        }
    }
    z->own = !same;
    if (!z->own && !slot) {
        gp_make_defs();
        memcpy(z->k, gp_def[side].z[i].k, sizeof(z->k));
    }
    return 0;
}

int kobitokey_pad_zone_write(int side, int zone, const uint8_t *in, size_t len) {
    if (side < 0 || side > 1 || zone < 0 || zone >= KOBITOKEY_PAD_PAGE_ZONES || len < GP_ZONE_WIRE) {
        return -EINVAL;
    }
    gp_ensure();
    if (!gp_staging[side]) {
        gp_stage[side] = gp_live[side];
        gp_staging[side] = true;
    }
    struct gp_zone z = {0};
    int err = gp_parse_zone(side, zone, in, &z, false);
    if (err) {
        return err;
    }
    gp_stage[side].z[zone] = z;
    return 0;
}

int kobitokey_pad_write(int side, const uint8_t *in, size_t len) {
    if (side < 0 || side > 1 || len < 8) {
        return -EINVAL;
    }
    gp_ensure();
    const uint8_t count = in[0];
    if (count < 1 || count > KOBITOKEY_PAD_PAGE_ZONES) {
        return -EINVAL;
    }
    struct gp_side g = gp_staging[side] ? gp_stage[side] : gp_live[side];
    gp_staging[side] = false;
    g.count = count;
    g.notch = gp_clamp(in[1], 2, 60);
    g.hold = gp_clamp(sys_get_le16(in + 2), 100, 5000);
    g.tap = gp_clamp(sys_get_le16(in + 4), 50, 1000);
    g.dtap = gp_clamp(sys_get_le16(in + 6), 100, 1000);
    for (int i = count; i < GESTUREPAD_ZONE_MAX; i++) {
        memset(&g.z[i], 0, sizeof(g.z[i])); /* 使わない区画は空に(比べるとき同じになるように) */
    }
    gp_live[side] = g;
    gp_apply();
#if IS_ENABLED(CONFIG_KOBITOKEY_PREFS)
    if (side == 1) {
        kobitokey_prefs_sync_peer();
    }
#endif
    return 0;
}

/* ----- V138: レイヤーごとのパッド ----- */

int kobitokey_pad_layer_read(int slot, uint8_t *out, size_t max) {
    if (slot < 0 || slot >= GP_LSLOTS || max < 4) {
        return -EINVAL;
    }
    gp_ensure();
    const struct gp_lslot *g = &gp_ls[slot];
    uint8_t *p = out;
    *p++ = GP_LSLOTS;
    *p++ = g->lp1;
    *p++ = g->side;
    *p++ = g->lp1 ? g->count : 0;
    for (int i = 0; g->lp1 && i < g->count; i++) {
        const struct gp_zone *z = &g->z[i];
        if (p + GP_ZONE_WIRE > out + max) {
            return -ENOMEM;
        }
        *p++ = z->mode;
        *p++ = z->unlock;
        *p++ = z->color;
        for (int j = 0; j < GP_KEYS; j++) {
            sys_put_le16(z->k[j].lid, p);
            sys_put_le32(z->k[j].p1, p + 2);
            sys_put_le32(z->k[j].p2, p + 6);
            p += 10;
        }
    }
    return p - out;
}

int kobitokey_pad_layer_zone_write(int slot, int zone, const uint8_t *in, size_t len) {
    if (slot < 0 || slot >= GP_LSLOTS || zone < 0 || zone >= KOBITOKEY_PAD_PAGE_ZONES ||
        len < GP_ZONE_WIRE) {
        return -EINVAL;
    }
    gp_ensure();
    if (!gp_ls_staging[slot]) {
        gp_ls_stage[slot] = gp_ls[slot];
        gp_ls_staging[slot] = true;
    }
    struct gp_zone z = {0};
    int err = gp_parse_zone(0, zone, in, &z, true);
    if (err) {
        return err;
    }
    gp_ls_stage[slot].z[zone] = z;
    return 0;
}

int kobitokey_pad_layer_write(int slot, int lp1, int side, int count) {
    if (slot < 0 || slot >= GP_LSLOTS || lp1 < 0 || lp1 > ZMK_KEYMAP_LAYERS_LEN || side < 0 ||
        side > 1) {
        return -EINVAL;
    }
    gp_ensure();
    struct gp_lslot g = {0};
    if (lp1) {
        if (count < 1 || count > KOBITOKEY_PAD_PAGE_ZONES) {
            return -EINVAL;
        }
        g = gp_ls_staging[slot] ? gp_ls_stage[slot] : gp_ls[slot];
        g.lp1 = lp1;
        g.side = side;
        g.count = count;
        for (int i = count; i < GESTUREPAD_ZONE_MAX; i++) {
            memset(&g.z[i], 0, sizeof(g.z[i]));
        }
    }
    gp_ls_staging[slot] = false;
    gp_ls[slot] = g;
    gp_apply();
    return 0;
}

/* レイヤーが変わったら、使うパッドを選び直す(枠が1つも無ければ何もしない)。 */
static int gp_layer_listener(const zmk_event_t *eh) {
    for (int s = 0; s < GP_LSLOTS; s++) {
        if (gp_ls[s].lp1) {
            gp_apply();
            break;
        }
    }
    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(gp_layer_pad, gp_layer_listener);
ZMK_SUBSCRIPTION(gp_layer_pad, zmk_layer_state_changed);

bool kobitokey_pad_unsaved(void) {
    return gp_loaded && (memcmp(gp_live, gp_saved, sizeof(gp_live)) != 0 ||
                         memcmp(gp_ls, gp_ls_saved, sizeof(gp_ls)) != 0);
}

int kobitokey_pad_save(void) {
    gp_ensure();
    gp_make_defs();
    uint32_t fp = gp_fnv(gp_def, sizeof(gp_def));
    int ret = settings_save_one("kcpad/s", gp_live, sizeof(gp_live));
    if (ret == 0) {
        ret = settings_save_one("kcpad/l", gp_ls, sizeof(gp_ls));
    }
    if (ret == 0) {
        ret = settings_save_one("kcpad/fp", &fp, sizeof(fp));
    }
    if (ret == 0) {
        memcpy(gp_saved, gp_live, sizeof(gp_saved));
        memcpy(gp_ls_saved, gp_ls, sizeof(gp_ls_saved));
    }
    return ret;
}

int kobitokey_pad_discard(void) {
    gp_ensure();
    memcpy(gp_live, gp_saved, sizeof(gp_live));
    memcpy(gp_ls, gp_ls_saved, sizeof(gp_ls));
    memset(gp_ls_staging, 0, sizeof(gp_ls_staging));
    gp_apply();
    return 0;
}

int kobitokey_pad_reset(void) {
    gp_use_defaults();
    gp_loaded = true;
    gp_apply();
    settings_delete("kcpad/fp");
    settings_delete("kcpad/l");
    return settings_delete("kcpad/s");
}

/* 左手へ: 左手のパッドの形。右手の保存していない変更が無く、最初の値のままなら「自分の最初の値で」。 */
void kobitokey_pad_peer_out(bool keep) {
    gp_ensure();
    keep = keep && !kobitokey_pad_unsaved();
    uint8_t w[KC_PEER_BYTES] = {0};
    if (keep && memcmp(&gp_live[1], &gp_def[1], sizeof(gp_def[1])) == 0) {
        kobitokey_peer_send(KC_PEER_PAD, KC_PEER_KEEP | KC_PEER_DEFAULTS, w);
        gp_lov_force = true;
        gp_apply();
        return;
    }
    gp_side_layout(&gp_live[1], w);
    kobitokey_peer_send(KC_PEER_PAD, keep ? KC_PEER_KEEP : 0, w);
    gp_lov_force = true; /* つなぎ直した左手は、今のレイヤーのパッドを知らない */
    gp_apply();
}

static int gp_set_cb(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg) {
    if (settings_name_steq(name, "s", NULL) && len == sizeof(gp_loaded_v)) {
        gp_loaded_v_found = read_cb(cb_arg, gp_loaded_v, sizeof(gp_loaded_v)) == sizeof(gp_loaded_v);
    } else if (settings_name_steq(name, "l", NULL) && len == sizeof(gp_ls_loaded_v)) {
        gp_ls_loaded_found = read_cb(cb_arg, gp_ls_loaded_v, sizeof(gp_ls_loaded_v)) == sizeof(gp_ls_loaded_v);
    } else if (settings_name_steq(name, "fp", NULL) && len == sizeof(gp_loaded_fp)) {
        gp_loaded_fp_found = read_cb(cb_arg, &gp_loaded_fp, sizeof(gp_loaded_fp)) == sizeof(gp_loaded_fp);
    }
    return 0;
}

static int gp_commit_cb(void) {
    gp_ensure();
    if (gp_loaded_v_found) {
        gp_make_defs();
        if (gp_loaded_fp_found && gp_loaded_fp == gp_fnv(gp_def, sizeof(gp_def))) {
            memcpy(gp_live, gp_loaded_v, sizeof(gp_live));
            memcpy(gp_saved, gp_loaded_v, sizeof(gp_saved));
            if (gp_ls_loaded_found) {
                memcpy(gp_ls, gp_ls_loaded_v, sizeof(gp_ls));
                memcpy(gp_ls_saved, gp_ls_loaded_v, sizeof(gp_ls_saved));
            }
        } else {
            LOG_INF("gesturepad: keymap zones changed: dropping saved pad settings");
        }
        gp_loaded_v_found = false;
        gp_ls_loaded_found = false;
    }
    gp_apply();
    return 0;
}

#else /* 左手 */

static uint8_t gp_saved_l[GP_LAYOUT_BYTES], gp_def_l[GP_LAYOUT_BYTES];
static uint8_t gp_loaded_l[GP_LAYOUT_BYTES];
static bool gp_loaded_l_found;
static uint32_t gp_loaded_fp;
static bool gp_loaded_fp_found;
static bool gp_have_saved;

/*
 * V138: 左手は「全体のパッド」(右手から届いて覚えるもの)と、「今のレイヤーのパッド」
 * (右手がレイヤーの変わり目に送る。覚えない)を別に持って、後者があればそちらを使う。
 * 形が変わったときだけ入れ替える(開いていたら閉じる)。
 */
static uint8_t gp_glob_l[GP_LAYOUT_BYTES], gp_ov_l[GP_LAYOUT_BYTES], gp_cur_l[GP_LAYOUT_BYTES];
static bool gp_ov_on, gp_cur_ok;

static void gp_refresh_local(void) {
    const uint8_t *l = gp_ov_on ? gp_ov_l : gp_glob_l;
    gp_free = gp_ov_on && gp_ov_l[0] == 1;
    if (!gp_cur_ok || memcmp(gp_cur_l, l, GP_LAYOUT_BYTES) != 0) {
        gp_layout_apply(l);
        memcpy(gp_cur_l, l, GP_LAYOUT_BYTES);
        gp_cur_ok = true;
    }
}

static void gp_apply_local(const uint8_t *l) {
    memcpy(gp_glob_l, l, GP_LAYOUT_BYTES);
    gp_refresh_local();
}

static uint8_t gp_ov_in[KC_PEER_BYTES];

static void gp_ov_fn(struct k_work *work) {
    gp_ov_on = gp_ov_in[0] != 0;
    if (gp_ov_on) {
        memcpy(gp_ov_l, gp_ov_in + 1, GP_LAYOUT_BYTES);
    }
    gp_refresh_local();
}
static K_WORK_DEFINE(gp_ov_work, gp_ov_fn);

void kobitokey_pad_layer_peer_in(uint8_t flags, const uint8_t *buf) {
    ARG_UNUSED(flags);
    if (!buf) {
        return;
    }
    memcpy(gp_ov_in, buf, sizeof(gp_ov_in));
    if (gp_q_ready) {
        k_work_submit_to_queue(&gesturepad_workq, &gp_ov_work);
    }
}

static uint8_t gp_in[GP_LAYOUT_BYTES];
static uint8_t gp_in_flags;

static void gp_in_fn(struct k_work *work) {
    gp_layout_default(gp_def_l);
    if (gp_in_flags & KC_PEER_DEFAULTS) {
        gp_apply_local(gp_def_l);
        if (gp_have_saved) {
            LOG_INF("gesturepad: the right half is at its starting pad: so is this one");
            settings_delete("kcpad/p");
            settings_delete("kcpad/fp");
            gp_have_saved = false;
        }
        return;
    }
    gp_apply_local(gp_in);
    if ((gp_in_flags & KC_PEER_KEEP) &&
        (!gp_have_saved || memcmp(gp_saved_l, gp_in, sizeof(gp_in)) != 0)) {
        uint32_t fp = gp_fnv(gp_def_l, sizeof(gp_def_l));
        if (settings_save_one("kcpad/p", gp_in, sizeof(gp_in)) == 0 &&
            settings_save_one("kcpad/fp", &fp, sizeof(fp)) == 0) {
            memcpy(gp_saved_l, gp_in, sizeof(gp_in));
            gp_have_saved = true;
            LOG_INF("gesturepad: keeping the pad from the right half");
        }
    }
}
static K_WORK_DEFINE(gp_in_work, gp_in_fn);

void kobitokey_pad_peer_in(uint8_t flags, const uint8_t *buf) {
    gp_in_flags = flags;
    if (buf) {
        memcpy(gp_in, buf, sizeof(gp_in));
    }
    if (gp_q_ready) {
        k_work_submit_to_queue(&gesturepad_workq, &gp_in_work);
    }
}

static int gp_set_cb(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg) {
    if (settings_name_steq(name, "p", NULL) && len == sizeof(gp_loaded_l)) {
        gp_loaded_l_found = read_cb(cb_arg, gp_loaded_l, sizeof(gp_loaded_l)) == sizeof(gp_loaded_l);
    } else if (settings_name_steq(name, "fp", NULL) && len == sizeof(gp_loaded_fp)) {
        gp_loaded_fp_found = read_cb(cb_arg, &gp_loaded_fp, sizeof(gp_loaded_fp)) == sizeof(gp_loaded_fp);
    }
    return 0;
}

static void gp_load_fn(struct k_work *work) { gp_apply_local(gp_saved_l); }
static K_WORK_DEFINE(gp_load_work, gp_load_fn);

static int gp_commit_cb(void) {
    gp_layout_default(gp_def_l);
    if (gp_loaded_l_found && gp_loaded_fp_found && gp_loaded_fp == gp_fnv(gp_def_l, sizeof(gp_def_l))) {
        memcpy(gp_saved_l, gp_loaded_l, sizeof(gp_saved_l));
        gp_have_saved = true;
        if (gp_q_ready) {
            k_work_submit_to_queue(&gesturepad_workq, &gp_load_work);
        } else {
            gp_apply_local(gp_saved_l);
        }
    }
    gp_loaded_l_found = false;
    return 0;
}

#endif

SETTINGS_STATIC_HANDLER_DEFINE(kobitokey_pad, "kcpad", NULL, gp_set_cb, gp_commit_cb, NULL);

/* 起動時: キーマップの区画で始める(保存した値は settings の読み込みのあと)。 */
static void gp_start(void) {
    uint8_t l[GP_LAYOUT_BYTES];
    gp_layout_default(l);
#if GESTUREPAD_IS_CENTRAL
    gp_layout_apply(l);
    gp_apply_fn(NULL);
#else
    gp_apply_local(l);
#endif
}

int kobitokey_gesturepad_position(void)
{
    return gesturepad_last_position;
}

static int gesturepad_init(void)
{
    int ret;

    if (!device_is_ready(gesturepad_i2c.bus)) {
        LOG_ERR("Gesture pad I2C bus is not ready");
        return -ENODEV;
    }

    if (!gpio_is_ready_dt(&gesturepad_hi)) {
        LOG_ERR("Gesture pad HI pin is not ready");
        return -ENODEV;
    }

    ret = gpio_pin_configure_dt(&gesturepad_hi, GPIO_INPUT);
    if (ret < 0) {
        LOG_ERR("Failed to configure gesture pad HI pin: %d", ret);
        return ret;
    }

    gp_start();
    k_work_queue_init(&gesturepad_workq);
    k_work_queue_start(&gesturepad_workq, gesturepad_workq_stack,
                       K_THREAD_STACK_SIZEOF(gesturepad_workq_stack),
                       K_PRIO_PREEMPT(10),
                       &(struct k_work_queue_config){ .name = "gesturepad" });

    k_work_init_delayable(&gesturepad_read_work, gesturepad_read_work_handler);
    k_work_init_delayable(&gesturepad_arm_work, gesturepad_arm_work_handler);
    k_work_init_delayable(&gesturepad_boot_work, gesturepad_boot_work_handler);
#if defined(CONFIG_RGBLED_WIDGET) && SHOW_LAYER_COLORS
    k_work_init_delayable(&gesturepad_indicator_work, gesturepad_indicator_work_handler);
#endif
    k_work_init_delayable(&gesturepad_lock_work, gesturepad_lock_work_handler);
    k_work_init_delayable(&gesturepad_ptt_max_work, gesturepad_ptt_max_work_handler);
    gp_q_ready = true;

    gpio_init_callback(&gesturepad_hi_callback, gesturepad_hi_interrupt_handler,
                       BIT(gesturepad_hi.pin));

    ret = gpio_add_callback(gesturepad_hi.port, &gesturepad_hi_callback);
    if (ret < 0) {
        LOG_ERR("Failed to add gesture pad HI callback: %d", ret);
        return ret;
    }

    /* HI/BUZ はアクティブLOWのパルス出力(プッシュプル、プルアップ不要)。
     * devicetree 側の GPIO_ACTIVE_LOW と合わせて、論理的な「アクティブへ
     * 遷移」で取る(物理的な立ち下がりと自動的に一致する)。 */
    ret = gpio_pin_interrupt_configure_dt(&gesturepad_hi, GPIO_INT_EDGE_TO_ACTIVE);
    if (ret < 0) {
        LOG_ERR("Failed to configure gesture pad HI interrupt: %d", ret);
        gpio_remove_callback(gesturepad_hi.port, &gesturepad_hi_callback);
        return ret;
    }

    /* 起動から BOOT_GUARD_MS 後(この初期化は既にその一部を使っている)。 */
    {
        const int64_t wait_ms =
            CONFIG_KOBITOKEY_GESTUREPAD_BOOT_GUARD_MS - k_uptime_get();

        k_work_schedule_for_queue(&gesturepad_workq, &gesturepad_boot_work,
                                  K_MSEC(wait_ms > 0 ? wait_ms : 0));
    }

    LOG_INF("Gesture pad ready (I2C addr 0x%02x); "
            "sensor activation/thresholds not yet configured",
            gesturepad_i2c.addr);

    return 0;
}

/*
 * POST_KERNEL 55: haptic と同じ理由でI2C(50)/GPIO(40)の後に置く。
 * 両者は i2c1 を共有するが、初期化の順序自体はどちらが先でも構わない
 * (Zephyr の I2C サブシステムがバスアクセスを直列化する)。
 */
#define GESTUREPAD_INIT_PRIORITY 55
BUILD_ASSERT(GESTUREPAD_INIT_PRIORITY > CONFIG_I2C_INIT_PRIORITY &&
                 GESTUREPAD_INIT_PRIORITY > CONFIG_GPIO_INIT_PRIORITY,
             "The gesture pad must initialise after the buses it talks over");

SYS_INIT(gesturepad_init, POST_KERNEL, GESTUREPAD_INIT_PRIORITY);
