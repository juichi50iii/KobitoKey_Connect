# 小人キー 公開版ファーム(コビトコネクト対応)

小人キー(無印)・小人キー改・超小人キーの3機種のファームを、1つの ZMK の設定から作ります。
キー配置・レイヤー・同時押し・トラックボール・パッドなどの設定は、ブラウザのページ「コビトコネクト」から、
USB でつないで変えられます(Android は Bluetooth でも。ファームを作り直さなくて大丈夫です)。

コビトコネクト: https://juichi50iii.github.io/kobito-connect/

## ファームの入れ方

### 1. ファームを手に入れる

このリポジトリを自分のアカウントに Fork すると、GitHub Actions がファームを作ります
(Actions のタブ → 一番上の実行 → 下の「firmware」をダウンロード)。
中身は次の7つです。

| 機種 | 右手 | 左手 | 親機(コビトコネクトの USB をつなぐ側) |
|---|---|---|---|
| 超小人キー | `KobitoKeyCho_right.uf2` | `KobitoKeyCho_left.uf2` | 右手 |
| 小人キー改 | `KobitoKeyKai_right.uf2` | `KobitoKeyKai_left.uf2` | 右手 |
| 小人キー(無印) | `KobitoKey_right.uf2` | `KobitoKey_left.uf2` | 左手 |

`settings_reset.uf2` は、キーボードに保存してある設定(Bluetooth のつなぎ先も)を消すファームです。

### 2. キーボードに入れる

前のファームから入れ替えるときは、先に左右とも設定を消してください(左右のつながりが古いまま残るのを防ぎます)。

1. 片手を USB でつなぎ、リセットボタンをすばやく2回押す(XIAO のドライブが出てくる)
2. `settings_reset.uf2` をドライブに入れる。もう片方も同じように
3. もう一度2回押して、その手のファーム(上の表)を入れる。もう片方も同じように
4. パソコンの Bluetooth の設定から、前のキーボードを削除してつなぎ直す

Bluetooth に出てくる名前は、超小人キーが「Cho KobitoKey」、小人キー改が「KobitoKey Kai」、小人キー(無印)が「KobitoKey」です。

### 3. コビトコネクトでつなぐ

パソコン(Mac・Windows)では、Chrome か Edge でコビトコネクトを開き、「USBでつなぐ」。
USB のケーブルは親機の側(上の表)につなぎます。Mac・Windows のブラウザは、キーボードに Bluetooth ではつなげません。
Android の Chrome では、「Bluetoothでつなぐ」でつなげます。iPhone・iPad では使えません。
このファームは ZMK Studio には対応していません(コビトコネクトを使ってください)。

## 今の keymap を移す

自分でキーマップを直して使っていた人は、コビトコネクトで今の keymap をそのまま移せます。

1. コビトコネクトを開く(つながずに「デモ」でも、つないでからでも)
2. 「コードの読み書き」→「keymap を読み込む」に、今の `config/KobitoKey.keymap` を貼る(ファイルを選んでも、落としても読めます)
3. キー配置・レイヤーの名前・同時押しが写るので、画面で確かめる
4. つないでいるなら、上の帯の「キーボードに保存」でそのまま使えます
5. ファイルにも残すときは、同じ画面の「書き出す」で出てきたファイルを、Fork したこのリポジトリの同じ名前のファイルに貼って push(keymap は、超・改なら `config/KobitoKeyChoKai.keymap`、無印なら `config/KobitoKey.keymap`)

- 自分で作ったマクロや長押し(behaviors)も、書き出すファイルに入ります。ただし、キーボードに入れるまではその動きがキーボードに無いので、そのキーは手順5でファームを作り直して入れてから使えます。
- トラックボールの速さなどは読み込みません。読み込んだあと「トラックボール」の画面で合わせてください。
- ボールの役割(このレイヤーではスクロール、など)はレイヤーの番号で付いています。レイヤーの並びが下の表と違うときは、読み込んだあとの知らせを見て合わせてください。
- keymap などのファイルを変えてファームを入れ直すと、キーボードに保存してあった設定は、ファイルの値に戻ります。

## 最初のキーの並び(3機種共通)

BASE の短押しは QWERTY。長押しで入るレイヤーは次のとおりです。

| キー(位置) | 短押し | 長押し |
|---|---|---|
| Y(5) | Y | FINE SCROLL(5) |
| P(9) | P | SCROLL(4) |
| J(16) | J | NUMBER(1) |
| K(17) | K | FUNCTION(2) |
| 左Alt(31) | 左Alt | NUMBER(1) |
| スペース(33) | スペース | FUNCTION(2) |
| Enter(36) | Enter | NUMBER(1) |
| 右Shift(38) | 右Shift | NUMBER(1) |
| /(39) | / | 右Alt |

| 番号 | レイヤー | 主な中身 | 右のボール |
|---|---|---|---|
| 0 | BASE | QWERTY | カーソル(左はスクロール) |
| 1 | NUMBER | 数字・記号・矢印 | Ctrl+矢印 |
| 2 | FUNCTION | F1〜F17・Delete | タブ切り替え |
| 3 | MOUSE | クリック(ボールを動かすと入る) | カーソル |
| 4 | SCROLL | 音量・明るさ | スクロール |
| 5 | FINE SCROLL | (下と同じ) | 細かいスクロール |
| 6 | BLE接続 | 接続先1〜5・消す | (下と同じ) |

同時押し: 英数(12+13)・かな(16+17)・Esc(0+1)・Tab(10+11)・BLE接続(32+37 を押している間)。
7〜11 は、コビトコネクトの「レイヤーを足す」用の空きです。

## ファイルの置き場所

| 機種 | keymap | 左右の設定(overlay・conf) |
|---|---|---|
| 超小人キー・小人キー改 | `config/KobitoKeyChoKai.keymap` | `config/boards/shields/KobitoKeyChoKai/` |
| 小人キー(無印) | `config/KobitoKey.keymap` | `config/boards/shields/KobitoKey/` |

超小人キーと小人キー改は、キーと親指の基板の配線が同じなので、同じファイルを使います。
小人キー改は、ビルドのときに `config/snippets/kobitokey-kai/` を足して、Bluetooth の名前を変え、ジェスチャーパッドを外しています。

## 手元でビルドする

docker があれば、GitHub と同じ手順で作れます(`scripts/build.sh` を同じコンテナで動かします)。

```bash
scripts/local-build.sh            # 全部
scripts/local-build.sh cho reset  # 超小人キーと settings_reset だけ
```

できたファームは `firmware/` に入ります。

ZMK の決まりの GitHub ビルド(build-user-config)を使わずに自前の手順にしているのは、
ZMK に小さいパッチ(`config/patches/zmk-hold-tap-runtime-term.patch`。コビトコネクトから長押しの判定時間を変えるため)を当てるのと、
小人キー改の右手で snippet を2つ使うためです。
