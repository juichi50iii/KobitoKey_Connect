/*
 * The menu pads' zones, changeable from the settings page (in
 * kobitokey_gesturepad.c). Side 0 is the right pad, 1 the left. Only the
 * right half (central) answers the page; it hands the left its part.
 *
 * Wire (read): count, tick(1), hold ms(2), tap ms(2), double-tap ms(2), then
 * per zone: mode, unlock, colour, n, then n x (local id(2), p1(4), p2(4)).
 * Write: each zone first (zone_write: mode, unlock, colour, 3 x key), then
 * the head (count, tick, hold, tap, double-tap), which puts them in use. A
 * zone not sent keeps what it had. (A whole pad does not fit one request.)
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define KOBITOKEY_PAD_PAGE_ZONES 4

int kobitokey_pad_read(int side, uint8_t *out, size_t max);
int kobitokey_pad_zone_write(int side, int zone, const uint8_t *in, size_t len);
int kobitokey_pad_write(int side, const uint8_t *in, size_t len);
bool kobitokey_pad_unsaved(void);

/*
 * V138: レイヤーごとのパッド(右手だけが持つ)。枠は KOBITOKEY_PAD_LAYER_SLOTS 個。
 * 1枠は「どのレイヤーの・どちらのパッド」と区画(数・動き方・解除・色・キー3つ)。
 * 目盛り・長押し・タップの数字は全体のものを使う。
 * 今いちばん上で効いているレイヤーから下へ探して、最初に枠があったものを使う。
 * 無ければ全体のパッド。
 *
 * Read: slot -> slots, layer+1 (0 = 空き), side, count, then count x zone
 *       (mode, unlock, colour, 3 x (local id(2), p1(4), p2(4))).
 * Write: zone_write(slot, zone, 33 bytes) for each zone, then
 *        write(slot, layer+1 (0 で空きに), side, count) で確定。
 */
#define KOBITOKEY_PAD_LAYER_SLOTS 6
int kobitokey_pad_layer_read(int slot, uint8_t *out, size_t max);
int kobitokey_pad_layer_zone_write(int slot, int zone, const uint8_t *in, size_t len);
int kobitokey_pad_layer_write(int slot, int lp1, int side, int count);
int kobitokey_pad_save(void);
int kobitokey_pad_discard(void);
int kobitokey_pad_reset(void);
