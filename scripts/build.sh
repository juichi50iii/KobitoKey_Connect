#!/usr/bin/env bash
# 小人キー 公開版のビルド手順(1本)。zmkfirmware/zmk-build-arm:3.5 のコンテナの中で動かす。
#   手元:   scripts/local-build.sh が docker でこれを呼ぶ
#   GitHub: .github/workflows/build.yml がこれを呼ぶ
#
# 使い方: build.sh <対象>...   対象 = cho | kai | muji | reset | all | log
#   WS  … west のワークスペース(この中に config/ がある)。既定 /workspace
#   OUT … できた .uf2 を置く所。既定 /output
#
# ZMK の決まりの GitHub ビルド(build-user-config)を使わないのは、
#   1. ZMK に小さいパッチ(patches/zmk-hold-tap-runtime-term.patch)を当てる。当てないと、
#      コビトコネクトで変えた長押しの判定時間がキーボードで効かない
#   2. 小人キー改の右手は snippet を2つ使う(決まりのビルドは1つしか渡せない)
# ため。
set -euo pipefail

WS="${WS:-/workspace}"
OUT="${OUT:-/output}"
[ $# -gt 0 ] || set -- all
targets=()
for t in "$@"; do [ "$t" = all ] && targets+=(cho kai muji reset) || targets+=("$t"); done
mkdir -p "$OUT"

cd "$WS"
if [ ! -d "$WS/.west" ]; then
  west init -l "$WS/config"
fi

# 前の試しで書き換えたファイルが残っていると west update が止まるので、先に戻す
for repo in "$WS/zmk" "$WS/zmk-driver-paw3222"; do
  if [ -d "$repo/.git" ]; then
    git -C "$repo" checkout -- .
    git -C "$repo" clean -fd >/dev/null
  fi
done

west update --fetch-opt=--filter=tree:0

# 長押しの判定時間・連打の判定時間を、コビトコネクトから変えられるようにする
# (kobitokey_hold_tap_term_ms / kobitokey_hold_tap_quick_ms を ZMK の hold-tap が読む)
ht_patch="$WS/config/patches/zmk-hold-tap-runtime-term.patch"
if git -C "$WS/zmk" apply --check "$ht_patch" 2>/dev/null; then
  git -C "$WS/zmk" apply "$ht_patch"
elif ! git -C "$WS/zmk" apply --reverse --check "$ht_patch" 2>/dev/null; then
  echo "ZMK hold-tap term patch does not apply cleanly" >&2
  exit 1
fi

west zephyr-export

build_one() {
  local name="$1" shield="$2" snippet="${3:-}" extra_conf="${4:-}"
  local build_dir="$WS/build/$name"
  local cmake_args=("-DZMK_CONFIG=$WS/config" "-DSHIELD=$shield")
  [ -n "$snippet" ] && cmake_args+=("-DSNIPPET=$snippet")
  [ -n "$extra_conf" ] && cmake_args+=("-DEXTRA_CONF_FILE=$extra_conf")
  west build -p always -s "$WS/zmk/app" -d "$build_dir" -b seeeduino_xiao_ble -- "${cmake_args[@]}"
  cp "$build_dir/zephyr/zmk.uf2" "$OUT/$name.uf2"
  echo "built: $OUT/$name.uf2"
}

for target in "${targets[@]}"; do
  case "$target" in
    cho)   # 超小人キー: 右手が親機(コビトコネクトは右手の USB)
      build_one KobitoKeyCho_right "KobitoKeyChoKai_right rgbled_adapter" kobitokey-connect-usb
      build_one KobitoKeyCho_left  "KobitoKeyChoKai_left rgbled_adapter"
      ;;
    kai)   # 小人キー改: 超と同じで、ジェスチャーパッドだけ止める(snippet kobitokey-kai)
      build_one KobitoKeyKai_right "KobitoKeyChoKai_right rgbled_adapter" "kobitokey-connect-usb;kobitokey-kai"
      build_one KobitoKeyKai_left  "KobitoKeyChoKai_left rgbled_adapter" kobitokey-kai
      ;;
    muji)  # 小人キー(無印): 左手が親機(コビトコネクトは左手の USB)
      build_one KobitoKey_left  "KobitoKey_left rgbled_adapter" kobitokey-connect-usb
      build_one KobitoKey_right "KobitoKey_right rgbled_adapter"
      ;;
    reset) # 設定を消す(左右どちらにも)
      build_one settings_reset settings_reset
      ;;
    log)   # 調べもの用: USB にログを出す超の左右(コビトコネクトの USB とは同時に使えない)
      build_one KobitoKeyCho_right-logging "KobitoKeyChoKai_right rgbled_adapter" zmk-usb-logging "$WS/config/logging.conf"
      build_one KobitoKeyCho_left-logging  "KobitoKeyChoKai_left rgbled_adapter" zmk-usb-logging "$WS/config/logging.conf"
      ;;
    *)
      echo "Usage: $0 [cho|kai|muji|reset|all|log]..." >&2
      exit 2
      ;;
  esac
done
