#pragma once

#include <stdbool.h>

/* V163: 動作確認の見張り(kobitokey_watch.c)。 */

/* 見張りを頼む(5秒続く。続けるには頼み直す)/ 止める */
void kobitokey_watch_set(bool on);
/* いちばん上で効いているレイヤー */
int kobitokey_watch_layer(void);
/* 親機のパッドが何かを送った(side 0 右) */
void kobitokey_watch_pad(int side);

/* V170: パッドの電極の見張り(16個のセンサーのうち、触れているもののビット)。
 * 左手の分は、位置 KOBITOKEY_PAD_WATCH_FIRST_POSITION + 番号 の押した/離したで右手に届く */
#include <stdint.h>
#define KOBITOKEY_PAD_WATCH_FIRST_POSITION 60
#define KOBITOKEY_PAD_WATCH_SENSORS 16
/* 見張りを頼む/止める(kobitokey_gesturepad.c。パッドの無い機種では何もしない) */
void kobitokey_pad_watch(bool on);
/* 左手へ見張りを頼む(behavior_prefs_sync.c、右手だけ) */
void kobitokey_peer_watch(bool on);
/* パッドの電極が変わった(side 0 右 / 1 左)→ USB へ */
void kobitokey_watch_pad_mask(int side, uint16_t mask);
