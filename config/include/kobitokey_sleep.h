/*
 * V152: 触らないと眠る(スリープのタイマー)。kobitokey_sleep.c を参照。
 */
#pragma once

#include <stdbool.h>

/* 使っている印(パッドに触れた・ページとやり取りした等、ZMK が数えないもの)。どのスレッドからでもよい */
void kobitokey_sleep_kick(void);

/* この起動が、眠りからキーで起きたものか(起動の振動を鳴らさないため) */
bool kobitokey_sleep_woke(void);
