/*
 * キーマップのレイヤーのうち、ファームに最初から入っているもの(status が okay)の数。
 * うしろの status = "reserved" は、ページの「レイヤーを足す」用の空き。指紋(保存分を
 * 捨てるかどうか)は最初から入っているものだけで取るので、空きを増やしても保存分は残る。
 */
#pragma once

#include <zephyr/devicetree.h>

#define KOBITOKEY_LAYER_ONE(n) +1
#define KOBITOKEY_STOCK_LAYERS                                                                     \
    (0 DT_FOREACH_CHILD_STATUS_OKAY(DT_INST(0, zmk_keymap), KOBITOKEY_LAYER_ONE))
