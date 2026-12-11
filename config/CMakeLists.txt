zephyr_library()
zephyr_library_include_directories(include)

zephyr_library_sources_ifdef(CONFIG_KOBITOKEY_HAPTIC src/kobitokey_haptic.c)
zephyr_library_sources_ifdef(CONFIG_KOBITOKEY_HAPTIC src/input_processor_haptic_right.c)
zephyr_library_sources_ifdef(CONFIG_KOBITOKEY_HAPTIC_HOLD_TICK src/kobitokey_hold_tick.c)

# 左右どちらにも積む。長押しを判断するのは central だけだが、鳴らす先が
# peripheral のときは向こうの behavior を名前で呼ぶので、向こうにも
# 実体が要る。
zephyr_library_sources_ifdef(CONFIG_KOBITOKEY_HAPTIC src/behavior_haptic_tick.c)
zephyr_library_sources_ifdef(CONFIG_KOBITOKEY_VBUS_SENSE src/kobitokey_vbus.c)
# V279 ドラッグロック(設定)。マウスを使う機種(超改・無印)すべて。クリックは central で処理される
zephyr_library_sources_ifdef(CONFIG_ZMK_POINTING src/kobitokey_click_lock.c)
# LED の差し込み(ページのレイヤー色など)。超改は VBUS_SENSE と一緒、無印(V157)は LED の部品があれば
if(CONFIG_KOBITOKEY_VBUS_SENSE OR CONFIG_RGBLED_WIDGET)
  zephyr_library_sources(src/kobitokey_rgbled_hook.c)
endif()
zephyr_library_sources_ifdef(CONFIG_KOBITOKEY_FOLD_SENSE src/kobitokey_fold.c)
zephyr_library_sources_ifdef(CONFIG_KOBITOKEY_HEALTH src/kobitokey_health.c)
zephyr_library_sources_ifdef(CONFIG_KOBITOKEY_BALL src/kobitokey_ball.c)
zephyr_library_sources_ifdef(CONFIG_KOBITOKEY_PREFS src/kobitokey_prefs.c)
zephyr_library_sources_ifdef(CONFIG_KOBITOKEY_PREFS src/behavior_prefs_sync.c)
zephyr_library_sources_ifdef(CONFIG_KOBITOKEY_SLEEP src/kobitokey_sleep.c)
zephyr_library_sources_ifdef(CONFIG_KOBITOKEY_CONNECT src/kobitokey_connect.c)
zephyr_library_sources_ifdef(CONFIG_KOBITOKEY_CONNECT src/kobitokey_hold_tap_term.c)  # V284 長押しの判定時間
zephyr_library_sources_ifdef(CONFIG_KOBITOKEY_CONNECT_USB src/kobitokey_connect_usb.c)
# ジェスチャーパッドだけは、モジュールのライブラリではなく app ターゲットに積む。
#
# ZMK のイベントは、どれかのリスナーがエラー(負の値)を返すとそこで打ち切られ、
# 後ろのリスナーに届かない。リスナーの順番はリンクされた順で、ライブラリは
# app の後ろに並ぶ。左手のジェスチャーが送ってくる位置は、キーマップに
# キー指定が無いのでキーマップのリスナーがエラーを返し、ライブラリ側の
# リスナー(gesturepad_left)まで届かなかった。app に積むと、ZMK 本体の
# ソースより前に並ぶ(zmk-rgbled-widget も同じやり方で本体より前にいる)。
# 自動で入るレイヤー(MOUSE)も app に積む。キーマップより先に「このキーで抜けるか」を
# 決めないと、抜けるキーが上のレイヤーのまま打たれてしまう(ZMK の temp_layer も app にいる)。
# V163: 動作確認の見張りは、同時押し・パッドが位置のイベントをつかむ前に拾うので、それより前に積む
if(CONFIG_KOBITOKEY_WATCH)
  target_sources(app PRIVATE src/kobitokey_watch.c)
  target_include_directories(app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/include)
endif()

if(CONFIG_KOBITOKEY_AUTO_LAYER)
  target_sources(app PRIVATE src/kobitokey_auto_layer.c)
  target_include_directories(app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/include)
endif()

if(CONFIG_KOBITOKEY_GESTUREPAD)
  target_sources(app PRIVATE src/kobitokey_gesturepad.c)
  target_include_directories(app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/include)
endif()

# 同時押しも app に積む。キーマップ(とホールドタップ)より先に位置のイベントを
# つかまないと、同時押しのキーがそのまま打たれてしまう(ZMK 本体の combo.c も app)。
if(CONFIG_KOBITOKEY_COMBO)
  target_sources(app PRIVATE src/kobitokey_combo.c)
  target_include_directories(app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/include)
endif()

zephyr_include_directories(${APPLICATION_SOURCE_DIR}/include)
