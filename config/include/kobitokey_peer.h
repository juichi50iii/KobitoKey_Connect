/*
 * Settings from the right half (which the page talks to) to the left
 * (behavior_prefs_sync.c). Each kind is 22 bytes, sent as three calls of the
 * `kcprefs` behavior on the left.
 */
#pragma once

#include <stdint.h>
#include <zephyr/sys/util.h>

#define KC_PEER_BYTES 22

#define KC_PEER_KEEP BIT(1)     /* the right has nothing unsaved: keep them */
#define KC_PEER_DEFAULTS BIT(2) /* the right is at its starting values: use yours */

enum {
    KC_PEER_PREFS = 0, /* kobitokey_prefs */
    KC_PEER_PAD = 1,   /* the left pad's zones and timings */
    KC_PEER_PADL = 2,  /* V138: the left pad's zones for the layer now on (not kept) */
};
#define KC_PEER_KINDS 3

/* Right half. */
void kobitokey_peer_send(uint8_t kind, uint8_t flags, const uint8_t *buf);

/* Left half: one kind came in whole (runs in the Bluetooth thread). */
void kobitokey_prefs_peer_in(uint8_t flags, const uint8_t *buf);
void kobitokey_pad_peer_in(uint8_t flags, const uint8_t *buf);
void kobitokey_pad_layer_peer_in(uint8_t flags, const uint8_t *buf);
