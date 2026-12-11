/*
 * 同時押し(コンボ)をページから書き換える(kobitokey_combo.c)。central だけ。
 * 1つの同時押しは 17 バイト: キーの数(1) キーの位置(4) ms(2) local id(2) p1(4) p2(4)。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define KOBITOKEY_COMBO_MAX 16
#define KOBITOKEY_COMBO_KEYS 4
#define KOBITOKEY_COMBO_WIRE 17

/* -> max, keys per combo, count, then count x 17 bytes. Returns the length. */
int kobitokey_combo_read(uint8_t *out, size_t max);
/* Stage one (index, 17 bytes); COMMIT puts the first count staged ones in use. */
int kobitokey_combo_stage(uint8_t idx, const uint8_t *in, size_t len);
int kobitokey_combo_commit(uint8_t count);
bool kobitokey_combo_unsaved(void);
int kobitokey_combo_save(void);
int kobitokey_combo_discard(void);
int kobitokey_combo_reset(void);
