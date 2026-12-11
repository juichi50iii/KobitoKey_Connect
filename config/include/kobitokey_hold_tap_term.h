/*
 * V284 長押しの判定時間(hold-tap の tapping term)。&mt・&lt など長押しを付けたキー全部に
 * 効く。コビトコネクトから変える(0 = ファームの値 = 200ms)。ZMK 側は
 * patches/zmk-hold-tap-runtime-term.patch がこの値を読む。
 * V286: 連打の判定時間(quick-tap)も。タップしてからこの時間内に同じキーを押さえると、
 * 長押しにならずタップの連打になる。0 = ファームの値(200ms)、1 = 使わない、50〜1000 = ms。
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

uint16_t kobitokey_hold_tap_term_get(void);
int kobitokey_hold_tap_term_set(uint16_t ms);
bool kobitokey_hold_tap_term_unsaved(void);
int kobitokey_hold_tap_term_save(void);
void kobitokey_hold_tap_term_discard(void);
int kobitokey_hold_tap_term_reset(void);

/* 連打の判定時間。0 = ファームの値、KOBITOKEY_HOLD_TAP_QUICK_OFF = 使わない */
uint16_t kobitokey_hold_tap_quick_get(void);
int kobitokey_hold_tap_quick_set(uint16_t v);

#define KOBITOKEY_HOLD_TAP_TERM_MIN_MS 100
#define KOBITOKEY_HOLD_TAP_TERM_MAX_MS 1000
#define KOBITOKEY_HOLD_TAP_QUICK_OFF 1
#define KOBITOKEY_HOLD_TAP_QUICK_MIN_MS 50
#define KOBITOKEY_HOLD_TAP_QUICK_MAX_MS 1000
