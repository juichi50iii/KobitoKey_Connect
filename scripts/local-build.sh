#!/usr/bin/env bash
# 手元の docker でビルドする。中身の手順は scripts/build.sh(GitHub のビルドと同じもの)。
#   scripts/local-build.sh cho kai muji reset   (何も書かなければ all)
#   できた .uf2 は ./firmware/ に置く(OUT_DIR で変えられる)
set -euo pipefail

repo_dir="$(cd "$(dirname "$0")/.." && pwd)"
output_dir="${OUT_DIR:-$repo_dir/firmware}"
image="zmkfirmware/zmk-build-arm:3.5"
workspace_volume="${ZMK_WORKSPACE_VOLUME:-kobitokey-zmk-workspace}"

mkdir -p "$output_dir"
docker volume create "$workspace_volume" >/dev/null

docker run --rm \
  --platform linux/amd64 \
  --mount "type=volume,src=$workspace_volume,dst=/workspace" \
  --mount "type=bind,src=$repo_dir/config,dst=/workspace/config,readonly" \
  --mount "type=bind,src=$repo_dir/scripts,dst=/scripts,readonly" \
  --mount "type=bind,src=$output_dir,dst=/output" \
  "$image" \
  bash /scripts/build.sh "$@"

echo "Built firmware: $output_dir"
