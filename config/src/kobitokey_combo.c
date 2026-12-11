/*
 * 同時押し(コンボ)を、ページから書き換えられるようにしたもの。
 *
 * ZMK の combo.c は、キーマップの combos ノードを組み立て時に固めてしまうので、
 * 走っている間に足したり消したりできない。そこで判定の仕組みは combo.c を
 * そのまま写し、表だけを RAM に持つ。最初の中身はキーマップの combos ノード
 * (kobitokey.dtsi で status = "disabled" にして、ZMK 本体の combo.c は
 * 動かないようにしてある)。ページで変えた中身は SAVE で保存し、キーマップの
 * 同時押しが変わったファームを入れたら保存分は捨てる(ファイルが勝つ)。
 *
 * 1つの同時押し(ページとのやり取り・保存とも同じ 17 バイト):
 *   キーの数(1) キーの位置(4) 同時とみなす ms(2) local id(2) p1(4) p2(4)
 *
 * リスナーは app に積む(CMakeLists.txt)。ZMK 本体の combo.c と同じく、
 * キーマップより前に位置のイベントを受け取らないといけない。
 */

#include <string.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <drivers/behavior.h>
#include <zmk/behavior.h>
#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/events/keycode_state_changed.h>
#include <zmk/hid.h>
#include <zmk/keymap.h>
#include <zmk/matrix.h>

#include <kobitokey_combo.h>

LOG_MODULE_REGISTER(kobitokey_combo, CONFIG_ZMK_LOG_LEVEL);

#define MAX_COMBOS KOBITOKEY_COMBO_MAX
#define MAX_COMBO_KEYS KOBITOKEY_COMBO_KEYS
BUILD_ASSERT(MAX_COMBOS <= 32, "the candidate mask is one word");

/* 同時押しの動きを呼ぶときの位置。キーマップ・パッドの仮想位置とぶつからない所。 */
#define COMBO_POSITION(i) (224 + (i))

/* ---------- 表 ---------- */

struct kcc {
    uint8_t n;
    uint8_t keys[MAX_COMBO_KEYS];
    uint16_t ms;
    struct zmk_behavior_binding b;
};

static struct kcc def[MAX_COMBOS], live[MAX_COMBOS], saved[MAX_COMBOS], staged[MAX_COMBOS];
static uint8_t def_n, live_n, saved_n;
static K_MUTEX_DEFINE(live_lock); /* the page's thread vs the work queue */

/* キーマップの combos ノード(無ければ空) */
#define CB_NODE DT_PATH(combos)
#if DT_NODE_EXISTS(CB_NODE)
#define CB_ONE(node)                                                                               \
    {                                                                                              \
        .n = MIN(DT_PROP_LEN(node, key_positions), MAX_COMBO_KEYS),                                \
        .keys = DT_PROP(node, key_positions),                                                      \
        .ms = DT_PROP_OR(node, timeout_ms, 50),                                                    \
        .b = ZMK_KEYMAP_EXTRACT_BINDING(0, node),                                                  \
    },
#define CB_LEN_OK(node)                                                                            \
    BUILD_ASSERT(DT_PROP_LEN(node, key_positions) <= MAX_COMBO_KEYS, "too many keys");
DT_FOREACH_CHILD(CB_NODE, CB_LEN_OK)
static const struct kcc dt_combos[] = {DT_FOREACH_CHILD(CB_NODE, CB_ONE)};
#define DT_COMBOS_N ARRAY_SIZE(dt_combos)
#else
static const struct kcc dt_combos[1];
#define DT_COMBOS_N 0
#endif

static bool same(const struct kcc *a, const struct kcc *b) {
    if (a->n != b->n || a->ms != b->ms || memcmp(a->keys, b->keys, a->n) != 0 ||
        a->b.param1 != b->b.param1 || a->b.param2 != b->b.param2) {
        return false;
    }
    if (!a->b.behavior_dev || !b->b.behavior_dev) {
        return a->b.behavior_dev == b->b.behavior_dev;
    }
    return strcmp(a->b.behavior_dev, b->b.behavior_dev) == 0;
}

static bool same_list(const struct kcc *a, uint8_t an, const struct kcc *b, uint8_t bn) {
    if (an != bn) {
        return false;
    }
    for (int i = 0; i < an; i++) {
        if (!same(&a[i], &b[i])) {
            return false;
        }
    }
    return true;
}

static uint32_t fingerprint(void) {
    uint32_t h = 2166136261u;
#define FNV(p, l)                                                                                  \
    do {                                                                                           \
        const uint8_t *_p = (const uint8_t *)(p);                                                  \
        for (size_t _i = 0; _i < (l); _i++) {                                                      \
            h = (h ^ _p[_i]) * 16777619u;                                                          \
        }                                                                                          \
    } while (0)
    for (int i = 0; i < def_n; i++) {
        const struct kcc *c = &def[i];
        FNV(&c->n, 1);
        FNV(c->keys, c->n);
        FNV(&c->ms, 2);
        if (c->b.behavior_dev) {
            FNV(c->b.behavior_dev, strlen(c->b.behavior_dev));
        }
        FNV(&c->b.param1, 4);
        FNV(&c->b.param2, 4);
    }
#undef FNV
    return h;
}

/* ---------- 17 バイトとのやり取り ---------- */

static void to_wire(const struct kcc *c, uint8_t *o) {
    memset(o, 0, KOBITOKEY_COMBO_WIRE);
    o[0] = c->n;
    memcpy(o + 1, c->keys, c->n);
    sys_put_le16(c->ms, o + 5);
    sys_put_le16(c->b.behavior_dev ? zmk_behavior_get_local_id(c->b.behavior_dev) : 0, o + 7);
    sys_put_le32(c->b.param1, o + 9);
    sys_put_le32(c->b.param2, o + 13);
}

static int from_wire(const uint8_t *i, struct kcc *c) {
    const uint8_t n = i[0];
    if (n < 2 || n > MAX_COMBO_KEYS) {
        return -EINVAL;
    }
    for (int k = 0; k < n; k++) {
        if (i[1 + k] >= ZMK_KEYMAP_LEN) {
            return -EINVAL;
        }
        for (int j = 0; j < k; j++) {
            if (i[1 + j] == i[1 + k]) {
                return -EINVAL;
            }
        }
    }
    const uint16_t id = sys_get_le16(i + 7);
    const char *name = zmk_behavior_find_behavior_name_from_local_id(id);
    if (!name) {
        return -ENODEV;
    }
    *c = (struct kcc){
        .n = n,
        .ms = CLAMP(sys_get_le16(i + 5), 10, 1000),
        .b =
            {
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_LOCAL_IDS_IN_BINDINGS)
                .local_id = id,
#endif
                .behavior_dev = name,
                .param1 = sys_get_le32(i + 9),
                .param2 = sys_get_le32(i + 13),
            },
    };
    memcpy(c->keys, i + 1, n);
    return 0;
}

/* ---------- 判定(ZMK の combo.c を写したもの) ---------- */

struct combo_cfg {
    int32_t key_positions[MAX_COMBO_KEYS];
    int16_t key_position_len;
    int32_t timeout_ms;
    struct zmk_behavior_binding behavior;
};

struct active_combo {
    uint16_t combo_idx;
    uint16_t key_positions_pressed_count;
    struct zmk_position_state_changed_event key_positions_pressed[MAX_COMBO_KEYS];
};

#ifndef CONFIG_ZMK_COMBO_MAX_PRESSED_COMBOS
#define CONFIG_ZMK_COMBO_MAX_PRESSED_COMBOS 4
#endif

static struct combo_cfg combos[MAX_COMBOS];
static int combo_count;

static uint8_t pressed_keys_count;
static struct zmk_position_state_changed_event pressed_keys[MAX_COMBO_KEYS];
static uint32_t candidates;
static int16_t fully_pressed_combo = INT16_MAX;
static uint32_t combo_lookup[ZMK_KEYMAP_LEN];
static struct active_combo active_combos[CONFIG_ZMK_COMBO_MAX_PRESSED_COMBOS];
static uint8_t active_combo_count;

static struct k_work_delayable timeout_task;
static int64_t timeout_task_timeout_at;

/* 表を入れ替える。短いものを先に(ZMK と同じ並び)。キーが押されている間は
 * やらない(呼ぶ側が待つ)。 */
static void build_tables(void) {
    combo_count = 0;
    memset(combo_lookup, 0, sizeof(combo_lookup));
    for (int len = 2; len <= MAX_COMBO_KEYS; len++) {
        for (int i = 0; i < live_n; i++) {
            const struct kcc *c = &live[i];
            if (c->n != len || !c->b.behavior_dev) {
                continue;
            }
            struct combo_cfg *d = &combos[combo_count];
            *d = (struct combo_cfg){
                .key_position_len = c->n,
                .timeout_ms = c->ms,
                .behavior = c->b,
            };
            for (int k = 0; k < c->n; k++) {
                d->key_positions[k] = c->keys[k];
                combo_lookup[c->keys[k]] |= BIT(combo_count);
            }
            combo_count++;
        }
    }
    LOG_INF("%d combos", combo_count);
}

static int setup_candidates_for_first_keypress(int32_t position) {
    candidates = combo_lookup[position];
    return __builtin_popcount(candidates);
}

static int filter_candidates(int32_t position) {
    candidates &= position < ZMK_KEYMAP_LEN ? combo_lookup[position] : 0;
    return MIN(__builtin_popcount(candidates), 2);
}

static int64_t first_candidate_timeout(void) {
    if (pressed_keys_count == 0) {
        return LLONG_MAX;
    }
    int64_t first_timeout = LLONG_MAX;
    for (int i = 0; i < combo_count; i++) {
        if (candidates & BIT(i)) {
            first_timeout = MIN(first_timeout, combos[i].timeout_ms);
        }
    }
    return pressed_keys[0].data.timestamp + first_timeout;
}

static inline bool candidate_is_completely_pressed(const struct combo_cfg *candidate) {
    return candidate->key_position_len == pressed_keys_count;
}

static int filter_timed_out_candidates(int64_t timestamp) {
    int remaining = 0;
    for (int i = 0; i < combo_count; i++) {
        if (candidates & BIT(i)) {
            if (pressed_keys[0].data.timestamp + combos[i].timeout_ms > timestamp) {
                remaining++;
            } else {
                candidates &= ~BIT(i);
            }
        }
    }
    return remaining;
}

static int capture_pressed_key(const struct zmk_position_state_changed *ev) {
    if (pressed_keys_count == MAX_COMBO_KEYS) {
        return ZMK_EV_EVENT_BUBBLE;
    }
    pressed_keys[pressed_keys_count++] = copy_raised_zmk_position_state_changed(ev);
    return ZMK_EV_EVENT_CAPTURED;
}

static int release_pressed_keys(void) {
    uint8_t count = pressed_keys_count;
    pressed_keys_count = 0;
    for (int i = 0; i < count; i++) {
        struct zmk_position_state_changed_event *ev = &pressed_keys[i];
        if (i == 0) {
            ZMK_EVENT_RELEASE(*ev);
        } else {
            ZMK_EVENT_RAISE(*ev);
        }
    }
    return count;
}

static int invoke_combo(int combo_idx, int64_t timestamp, bool pressed) {
    struct zmk_behavior_binding_event event = {
        .position = COMBO_POSITION(combo_idx),
        .timestamp = timestamp,
#if IS_ENABLED(CONFIG_ZMK_SPLIT)
        .source = ZMK_POSITION_STATE_CHANGE_SOURCE_LOCAL,
#endif
    };
    return zmk_behavior_invoke_binding(&combos[combo_idx].behavior, event, pressed);
}

static void move_pressed_keys_to_active_combo(struct active_combo *active_combo) {
    int combo_length = MIN(pressed_keys_count, combos[active_combo->combo_idx].key_position_len);
    for (int i = 0; i < combo_length; i++) {
        active_combo->key_positions_pressed[i] = pressed_keys[i];
    }
    active_combo->key_positions_pressed_count = combo_length;
    for (int i = 0; i + combo_length < pressed_keys_count; i++) {
        pressed_keys[i] = pressed_keys[i + combo_length];
    }
    pressed_keys_count -= combo_length;
}

static struct active_combo *store_active_combo(int32_t combo_idx) {
    for (int i = 0; i < CONFIG_ZMK_COMBO_MAX_PRESSED_COMBOS; i++) {
        if (active_combos[i].combo_idx == UINT16_MAX) {
            active_combos[i].combo_idx = combo_idx;
            active_combo_count++;
            return &active_combos[i];
        }
    }
    return NULL;
}

static void activate_combo(int combo_idx) {
    struct active_combo *active_combo = store_active_combo(combo_idx);
    if (active_combo == NULL) {
        release_pressed_keys();
        return;
    }
    move_pressed_keys_to_active_combo(active_combo);
    invoke_combo(combo_idx, active_combo->key_positions_pressed[0].data.timestamp, true);
}

static void deactivate_combo(int active_combo_index) {
    active_combo_count--;
    if (active_combo_index != active_combo_count) {
        memcpy(&active_combos[active_combo_index], &active_combos[active_combo_count],
               sizeof(struct active_combo));
    }
    active_combos[active_combo_count] = (struct active_combo){0};
    active_combos[active_combo_count].combo_idx = UINT16_MAX;
}

static bool release_combo_key(int32_t position, int64_t timestamp) {
    for (int a = 0; a < active_combo_count; a++) {
        struct active_combo *active_combo = &active_combos[a];
        bool key_released = false;
        bool all_keys_pressed = active_combo->key_positions_pressed_count ==
                                combos[active_combo->combo_idx].key_position_len;
        bool all_keys_released = true;
        for (int i = 0; i < active_combo->key_positions_pressed_count; i++) {
            if (key_released) {
                active_combo->key_positions_pressed[i - 1] = active_combo->key_positions_pressed[i];
                all_keys_released = false;
            } else if (active_combo->key_positions_pressed[i].data.position != position) {
                all_keys_released = false;
            } else {
                key_released = true;
            }
        }
        if (key_released) {
            active_combo->key_positions_pressed_count--;
            if (all_keys_pressed) {
                invoke_combo(active_combo->combo_idx, timestamp, false);
            }
            if (all_keys_released) {
                deactivate_combo(a);
            }
            return true;
        }
    }
    return false;
}

static int cleanup(void) {
    k_work_cancel_delayable(&timeout_task);
    candidates = 0;
    if (fully_pressed_combo != INT16_MAX) {
        activate_combo(fully_pressed_combo);
        fully_pressed_combo = INT16_MAX;
    }
    return release_pressed_keys();
}

static void update_timeout_task(void) {
    int64_t first_timeout = first_candidate_timeout();
    if (timeout_task_timeout_at == first_timeout) {
        return;
    }
    if (first_timeout == LLONG_MAX) {
        timeout_task_timeout_at = 0;
        k_work_cancel_delayable(&timeout_task);
        return;
    }
    if (k_work_schedule(&timeout_task, K_MSEC(MAX(first_timeout - k_uptime_get(), 0))) >= 0) {
        timeout_task_timeout_at = first_timeout;
    }
}

static int position_state_down(struct zmk_position_state_changed *data) {
    int num_candidates;
    if (!pressed_keys_count) {
        if (data->position >= ZMK_KEYMAP_LEN) {
            return ZMK_EV_EVENT_BUBBLE;
        }
        num_candidates = setup_candidates_for_first_keypress(data->position);
        if (num_candidates == 0) {
            return ZMK_EV_EVENT_BUBBLE;
        }
    } else {
        filter_timed_out_candidates(data->timestamp);
        num_candidates = filter_candidates(data->position);
    }

    int ret = capture_pressed_key(data);
    update_timeout_task();

    if (num_candidates) {
        for (int i = 0; i < combo_count; i++) {
            if (candidates & BIT(i)) {
                if (candidate_is_completely_pressed(&combos[i])) {
                    fully_pressed_combo = i;
                    if (num_candidates == 1) {
                        cleanup();
                    }
                }
                return ret;
            }
        }
    } else {
        cleanup();
        return ret;
    }
    return -EINVAL;
}

static int position_state_up(struct zmk_position_state_changed *data) {
    int released_keys = cleanup();
    if (release_combo_key(data->position, data->timestamp)) {
        return ZMK_EV_EVENT_HANDLED;
    }
    if (released_keys > 1) {
        struct zmk_position_state_changed_event dupe_ev =
            copy_raised_zmk_position_state_changed(data);
        ZMK_EVENT_RAISE(dupe_ev);
        return ZMK_EV_EVENT_CAPTURED;
    }
    return ZMK_EV_EVENT_BUBBLE;
}

static void combo_timeout_handler(struct k_work *item) {
    if (timeout_task_timeout_at == 0 || k_uptime_get() < timeout_task_timeout_at) {
        return;
    }
    if (filter_timed_out_candidates(timeout_task_timeout_at) == 0) {
        cleanup();
    }
    update_timeout_task();
}

static int combo_listener(const zmk_event_t *eh) {
    struct zmk_position_state_changed *data = as_zmk_position_state_changed(eh);
    if (data == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }
    return data->state ? position_state_down(data) : position_state_up(data);
}

ZMK_LISTENER(kobitokey_combo, combo_listener);
ZMK_SUBSCRIPTION(kobitokey_combo, zmk_position_state_changed);

/* 表の入れ替えは、イベントと同じシステムのワークキューで、キーが離れてから。 */
static void apply_fn(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(apply_work, apply_fn);
static void apply_fn(struct k_work *work) {
    if (pressed_keys_count || active_combo_count) {
        k_work_reschedule(&apply_work, K_MSEC(50));
        return;
    }
    k_mutex_lock(&live_lock, K_FOREVER);
    build_tables();
    k_mutex_unlock(&live_lock);
}
static void apply_soon(void) { k_work_reschedule(&apply_work, K_NO_WAIT); }

/* ---------- 保存 ---------- */

static uint8_t loaded_blob[1 + MAX_COMBOS * KOBITOKEY_COMBO_WIRE];
static int loaded_len = -1;
static uint32_t loaded_fp;
static bool loaded_fp_found;

static int cb_set(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg) {
    if (settings_name_steq(name, "v", NULL) && len >= 1 && len <= sizeof(loaded_blob)) {
        int n = read_cb(cb_arg, loaded_blob, len);
        loaded_len = n == (int)len ? n : -1;
    } else if (settings_name_steq(name, "fp", NULL) && len == sizeof(loaded_fp)) {
        loaded_fp_found = read_cb(cb_arg, &loaded_fp, sizeof(loaded_fp)) == sizeof(loaded_fp);
    }
    return 0;
}

/* 保存分は local id で書いてあるので、behavior の番号表が読み込まれた後
 * (commit)で名前に戻す。 */
static int cb_commit(void) {
    if (loaded_len < 0) {
        return 0;
    }
    const int n = loaded_blob[0];
    bool ok = loaded_fp_found && loaded_fp == fingerprint() && n <= MAX_COMBOS &&
              loaded_len == 1 + n * KOBITOKEY_COMBO_WIRE;
    struct kcc t[MAX_COMBOS];
    for (int i = 0; ok && i < n; i++) {
        ok = from_wire(loaded_blob + 1 + i * KOBITOKEY_COMBO_WIRE, &t[i]) == 0;
    }
    loaded_len = -1;
    if (!ok) {
        LOG_INF("combos in the keymap changed (or saved ones unreadable): using the keymap's");
        return 0;
    }
    k_mutex_lock(&live_lock, K_FOREVER);
    memcpy(live, t, sizeof(t[0]) * n);
    memcpy(saved, t, sizeof(t[0]) * n);
    live_n = saved_n = n;
    k_mutex_unlock(&live_lock);
    apply_soon();
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(kobitokey_combo, "kccombo", NULL, cb_set, cb_commit, NULL);

/* ---------- ページから ---------- */

int kobitokey_combo_read(uint8_t *out, size_t max) {
    if (max < 3 + (size_t)live_n * KOBITOKEY_COMBO_WIRE) {
        return -ENOMEM;
    }
    k_mutex_lock(&live_lock, K_FOREVER);
    out[0] = MAX_COMBOS;
    out[1] = MAX_COMBO_KEYS;
    out[2] = live_n;
    for (int i = 0; i < live_n; i++) {
        to_wire(&live[i], out + 3 + i * KOBITOKEY_COMBO_WIRE);
    }
    const int n = 3 + live_n * KOBITOKEY_COMBO_WIRE;
    k_mutex_unlock(&live_lock);
    return n;
}

int kobitokey_combo_stage(uint8_t idx, const uint8_t *in, size_t len) {
    if (idx >= MAX_COMBOS || len < KOBITOKEY_COMBO_WIRE) {
        return -EINVAL;
    }
    return from_wire(in, &staged[idx]);
}

int kobitokey_combo_commit(uint8_t count) {
    if (count > MAX_COMBOS) {
        return -EINVAL;
    }
    k_mutex_lock(&live_lock, K_FOREVER);
    memcpy(live, staged, sizeof(staged[0]) * count);
    live_n = count;
    k_mutex_unlock(&live_lock);
    apply_soon();
    return 0;
}

bool kobitokey_combo_unsaved(void) {
    k_mutex_lock(&live_lock, K_FOREVER);
    const bool u = !same_list(live, live_n, saved, saved_n);
    k_mutex_unlock(&live_lock);
    return u;
}

int kobitokey_combo_save(void) {
    static uint8_t blob[1 + MAX_COMBOS * KOBITOKEY_COMBO_WIRE];
    k_mutex_lock(&live_lock, K_FOREVER);
    const uint8_t n = live_n;
    struct kcc keep[MAX_COMBOS];
    memcpy(keep, live, sizeof(live));
    k_mutex_unlock(&live_lock);
    blob[0] = n;
    for (int i = 0; i < n; i++) {
        to_wire(&keep[i], blob + 1 + i * KOBITOKEY_COMBO_WIRE);
    }
    uint32_t fp = fingerprint();
    int ret = settings_save_one("kccombo/v", blob, 1 + n * KOBITOKEY_COMBO_WIRE);
    if (ret == 0) {
        ret = settings_save_one("kccombo/fp", &fp, sizeof(fp));
    }
    if (ret == 0) {
        k_mutex_lock(&live_lock, K_FOREVER);
        memcpy(saved, keep, sizeof(keep));
        saved_n = n;
        k_mutex_unlock(&live_lock);
    }
    return ret;
}

int kobitokey_combo_discard(void) {
    k_mutex_lock(&live_lock, K_FOREVER);
    memcpy(live, saved, sizeof(saved));
    live_n = saved_n;
    k_mutex_unlock(&live_lock);
    apply_soon();
    return 0;
}

int kobitokey_combo_reset(void) {
    k_mutex_lock(&live_lock, K_FOREVER);
    memcpy(live, def, sizeof(def));
    memcpy(saved, def, sizeof(def));
    live_n = saved_n = def_n;
    k_mutex_unlock(&live_lock);
    apply_soon();
    settings_delete("kccombo/fp");
    return settings_delete("kccombo/v");
}

static int combo_init(void) {
    for (int i = 0; i < CONFIG_ZMK_COMBO_MAX_PRESSED_COMBOS; i++) {
        active_combos[i].combo_idx = UINT16_MAX;
    }
    k_work_init_delayable(&timeout_task, combo_timeout_handler);
    def_n = MIN(DT_COMBOS_N, MAX_COMBOS);
    for (int i = 0; i < def_n; i++) {
        def[i] = dt_combos[i];
    }
    memcpy(live, def, sizeof(def));
    memcpy(saved, def, sizeof(def));
    live_n = saved_n = def_n;
    build_tables();
    return 0;
}

SYS_INIT(combo_init, APPLICATION, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);
