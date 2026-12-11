/*
 * Settings from the settings page that are not about the ball or the keymap:
 * the LED (layer colours on/off, the closed-lid charge colours) and the
 * buzzes. Starting values come from Kconfig, so a half that never hears from
 * the page (the left one) runs exactly as its .conf says.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

struct kobitokey_prefs {
    uint8_t show_layers;  /* LED shows the layer colour */
    uint8_t charge_on;    /* closed-lid charge colours */
    uint8_t charging;     /* 3-bit RGB mask */
    uint8_t charged;
    uint8_t hap_scroll;   /* DRV2605L effects; 0 = silent */
    uint8_t hap_boot_long;
    uint8_t hap_boot_short;
    uint8_t hap_usb;
    uint8_t hap_pad_tick;
    uint8_t hap_pad_arm;
    uint8_t hap_pad_lock;
    uint8_t hap_pad_flick;
    uint8_t by_distance;  /* scroll buzz per distance rolled, not per speed */
    uint8_t sleep_min;    /* V152: minutes untouched before sleeping; 0 = never (kobitokey_sleep.c).
                           * V287: 121..125 = 3, 4, 6, 8, 12 hours (kobitokey_sleep_minutes) */
    uint16_t cool_min;    /* ms between buzzes when rolling fast */
    uint16_t cool_max;    /* ... and slow */
    uint16_t slow_speed;  /* counts per second */
    uint16_t fast_speed;
};

#define KOBITOKEY_PREFS_WIRE 22
/* V152: byte 13 of the wire is 0x80 | sleep_min. The bit tells a firmware that
 * knows the sleep timer (older ones send and expect 0 there). */
#define KOBITOKEY_PREFS_SLEEP_BIT 0x80
/* V287: sleep_min above 120 stands for hours (121 = 3 h ... 125 = 12 h). An older
 * firmware clamps it to 120, i.e. two hours, which is the nearest it can do. */
#define KOBITOKEY_SLEEP_CODE_MAX 125

/* The values in use. Loads them from settings on first use if the settings
 * subsystem has not got there yet (and it is safe to do so here). */
const struct kobitokey_prefs *kobitokey_prefs(void);
int kobitokey_prefs_set(const struct kobitokey_prefs *p);
bool kobitokey_prefs_unsaved(void);
int kobitokey_prefs_save(void);
int kobitokey_prefs_discard(void);
int kobitokey_prefs_reset(void);

void kobitokey_prefs_to_wire(const struct kobitokey_prefs *p, uint8_t *out);
void kobitokey_prefs_from_wire(const uint8_t *in, struct kobitokey_prefs *p);

/* True when the closed-lid charge display differs from the firmware's own
 * (other colours, or turned off): the early boot path, which runs before
 * settings can be read, must then leave the LED to the later one. */
bool kobitokey_prefs_charge_custom(void);

/* Split: the page only reaches the right half, so the right hands the same
 * values to the left (behavior_prefs_sync.c carries them). Central: send
 * soon (call after anything the page changed); nothing elsewhere. */
void kobitokey_prefs_sync_peer(void);
/* The pad's part of the same (gesture pad; nothing without one). */
void kobitokey_pad_peer_out(bool keep);
