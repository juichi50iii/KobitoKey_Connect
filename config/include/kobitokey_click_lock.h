/*
 * V279 ドラッグロック(設定)。クリックを決まった時間より長く押すと、離しても
 * 押したままになり、次に同じボタンを押すと離れる。時間はコビトコネクトから(0 = 使わない)。
 * V282: 効くボタンを選べる(ビット 0 左 / 1 右 / 2 中)。
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

/* 押したままになるまでの長さ(ms)。0 = ドラッグロックを使わない */
uint16_t kobitokey_click_lock_ms(void);
/* 効くボタン(ビット 0 左 / 1 右 / 2 中) */
uint8_t kobitokey_click_lock_mask(void);
/* ページから。すぐ効く。保存は kobitokey_click_lock_save() */
int kobitokey_click_lock_set(uint16_t ms, uint8_t mask);
bool kobitokey_click_lock_unsaved(void);
int kobitokey_click_lock_save(void);
void kobitokey_click_lock_discard(void);
int kobitokey_click_lock_reset(void);

#define KOBITOKEY_CLICK_LOCK_MAX_MS 3000
#define KOBITOKEY_CLICK_LOCK_MASK_ALL 0x07
#define KOBITOKEY_CLICK_LOCK_MASK_DEFAULT 0x01 /* 左だけ */
