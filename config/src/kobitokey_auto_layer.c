/*
 * KobitoKey auto layer: ZMK's temp-layer input processor
 * (app/src/pointing/input_processor_temp_layer.c, MIT, The ZMK Contributors)
 * with one change -- which keys keep the layer.
 *
 * ZMK's version takes a fixed list (excluded-positions); any other key
 * turns the layer off as it is pressed, before the keymap sees it, so the
 * key types whatever the layer below has there. That made a key assigned on
 * the MOUSE layer from the settings page useless unless the list in the
 * firmware was edited too: the left-hand clicks typed L, U and comma.
 *
 * Here a key keeps the layer when the layer gives it something of its own
 * (anything but &trans), read from the keymap at the moment it is pressed.
 * So what the page shows on the layer is what the key does.
 *
 * One more: either ball can bring the layer in, but only while it moves the
 * cursor on the base layer (the processor's first cell names the ball).
 * And a layer below the auto layer that is on and gives a ball a role of
 * its own (scroll on FUNCTION, say) keeps the auto layer out, and drops it
 * if it was in. Otherwise the ball's first move would turn on MOUSE above
 * it and MOUSE's cursor would win. Layers above the auto layer win anyway.
 *
 * And one for leaving: when something else turns the layer off (&to 0 on
 * the MOUSE layer's double tap), the ball's next twitch would turn it
 * straight back on, since a hand on the ball is never quite still. So after
 * that the layer waits until the ball has rested for require-prior-idle-ms
 * and then moves again.
 *
 * And one for keys on the layer (V208): pressing a key the layer keeps stops
 * the clock, so a held click or drag never loses the layer under it, and
 * letting go starts the full time again. Before, only the ball restarted the
 * time, so a click made after resting the ball could land just as the layer
 * timed out.
 *
 * Built into the app target (CMakeLists.txt), like the gesture pad, so this
 * listener runs before the keymap's and the layer is already off when the
 * keymap looks up a key that ends it.
 */

#define DT_DRV_COMPAT kobitokey_input_processor_auto_layer

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <drivers/input_processor.h>
#include <zephyr/logging/log.h>
#include <zmk/keymap.h>
#include <zmk/matrix.h>

#if IS_ENABLED(CONFIG_KOBITOKEY_BALL)
#include <kobitokey_ball.h>
#endif
#include <zmk/behavior.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/events/keycode_state_changed.h>
#include <zmk/events/layer_state_changed.h>

LOG_MODULE_REGISTER(kobitokey_auto_layer, CONFIG_ZMK_LOG_LEVEL);

#define AUTO_LAYER_MAX_ACTION_EVENTS 4

/* Constants and Types */
#define MAX_LAYERS ZMK_KEYMAP_LAYERS_LEN

struct temp_layer_config {
    int16_t require_prior_idle_ms;
};

struct temp_layer_state {
    uint8_t toggle_layer;
    bool is_active;
    int64_t last_tapped_timestamp;
    bool held_off;     /* turned off from outside; wait for the ball to rest */
    int64_t last_move; /* while held off */
    uint32_t timeout_ms; /* how long the layer stays after the last move (0 = no limit) */
};

struct temp_layer_data {
    const struct device *dev;
    struct k_mutex lock;
    struct temp_layer_state state;
};

/* Static Work Queue Items */
static struct k_work_delayable layer_disable_works[MAX_LAYERS];

/* Position Search */
/* A key keeps the layer if the layer gives it something of its own, that is
 * anything but "same as below". Read from the keymap as it is now, so keys
 * assigned from the settings page count at once. */
static bool position_is_excluded(uint8_t layer, uint32_t position) {
    if (position >= ZMK_KEYMAP_LEN) {
        return false;
    }
    const struct zmk_behavior_binding *b = zmk_keymap_get_layer_binding_at_idx(layer, position);
    return b && b->behavior_dev && strcmp(b->behavior_dev, "transparent") != 0;
}

/* Timing Check */
static bool should_quick_tap(const struct temp_layer_config *config, int64_t last_tapped,
                             int64_t current_time) {
    return (last_tapped + config->require_prior_idle_ms) > current_time;
}

/* Layer State Management */
static void update_layer_state(struct temp_layer_state *state, bool activate) {
    if (state->is_active == activate) {
        return;
    }

    state->is_active = activate;
    if (activate) {
        zmk_keymap_layer_activate(state->toggle_layer);
        LOG_DBG("Layer %d activated", state->toggle_layer);
    } else {
        zmk_keymap_layer_deactivate(state->toggle_layer);
        LOG_DBG("Layer %d deactivated", state->toggle_layer);
    }
}

struct layer_state_action {
    uint8_t layer;
    bool activate;
};

K_MSGQ_DEFINE(temp_layer_action_msgq, sizeof(struct layer_state_action),
              AUTO_LAYER_MAX_ACTION_EVENTS, 4);

static void layer_action_work_cb(struct k_work *work) {

    const struct device *dev = DEVICE_DT_INST_GET(0);
    struct temp_layer_data *data = (struct temp_layer_data *)dev->data;

    int ret = k_mutex_lock(&data->lock, K_FOREVER);
    if (ret < 0) {
        LOG_ERR("Error locking for updating %d", ret);
        return;
    }

    struct layer_state_action action;

    while (k_msgq_get(&temp_layer_action_msgq, &action, K_MSEC(10)) >= 0) {
        if (!action.activate) {
            if (zmk_keymap_layer_active(action.layer)) {
                update_layer_state(&data->state, false);
            }
        } else {
            update_layer_state(&data->state, true);
        }
    }

    k_mutex_unlock(&data->lock);
}

static K_WORK_DEFINE(layer_action_work, layer_action_work_cb);

/* Work Queue Callback */
static void layer_disable_callback(struct k_work *work) {
    struct k_work_delayable *d_work = k_work_delayable_from_work(work);
    int layer_index = ARRAY_INDEX(layer_disable_works, d_work);

    struct layer_state_action action = {.layer = layer_index, .activate = false};

    int ret = k_msgq_put(&temp_layer_action_msgq, &action, K_MSEC(10));
    k_work_submit(&layer_action_work);
}

#if IS_ENABLED(CONFIG_KOBITOKEY_BALL)
/* An active layer between base and the auto layer decides a ball's role. */
static bool role_below(uint8_t auto_layer) {
    for (int l = 1; l < auto_layer; l++) {
        const struct kobitokey_ball_layer *bl = kobitokey_ball_layer_get(l);
        if (bl && zmk_keymap_layer_active(l) &&
            (bl->side[0].mode != KOBITOKEY_BALL_INHERIT ||
             bl->side[1].mode != KOBITOKEY_BALL_INHERIT)) {
            return true;
        }
    }
    return false;
}

/* The ball moves the cursor on the base layer. */
static bool base_cursor(int side) {
    const struct kobitokey_ball_layer *bl = kobitokey_ball_layer_get(0);
    return bl && bl->side[side].mode == KOBITOKEY_BALL_CURSOR;
}
#else
static bool role_below(uint8_t auto_layer) { return false; }
#endif

/* Event Handlers */
static int handle_layer_state_changed(const struct device *dev, const zmk_event_t *eh) {
    struct temp_layer_data *data = (struct temp_layer_data *)dev->data;
    int ret = k_mutex_lock(&data->lock, K_FOREVER);
    if (ret < 0) {
        return ret;
    }
    if (!zmk_keymap_layer_active(zmk_keymap_layer_index_to_id(data->state.toggle_layer))) {
        LOG_DBG("Deactivating layer that was activated by this processor");
        if (data->state.is_active) {
            /* Not by this processor (its own exits clear is_active first). */
            data->state.held_off = true;
            data->state.last_move = k_uptime_get();
        }
        data->state.is_active = false;
        k_work_cancel_delayable(&layer_disable_works[data->state.toggle_layer]);
    } else if (data->state.is_active && role_below(data->state.toggle_layer)) {
        LOG_DBG("A layer below gives the ball a role; leaving the auto layer");
        k_work_cancel_delayable(&layer_disable_works[data->state.toggle_layer]);
        struct layer_state_action action = {.layer = data->state.toggle_layer, .activate = false};
        k_msgq_put(&temp_layer_action_msgq, &action, K_NO_WAIT);
        k_work_submit(&layer_action_work);
    }
    ret = k_mutex_unlock(&data->lock);
    if (ret < 0) {
        return ret;
    }

    return ZMK_EV_EVENT_BUBBLE;
}

static int handle_position_state_changed(const struct device *dev, const zmk_event_t *eh) {
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);

    struct temp_layer_data *data = (struct temp_layer_data *)dev->data;
    int ret = k_mutex_lock(&data->lock, K_FOREVER);
    if (ret < 0) {
        return ret;
    }

    if (data->state.is_active) {
        const uint8_t layer = data->state.toggle_layer;
        if (!position_is_excluded(layer, ev->position)) {
            if (ev->state) {
                LOG_DBG("Position not excluded, deactivating layer");
                update_layer_state(&data->state, false);
            }
        } else if (ev->state) {
            /* A key of the layer's own: hold the layer while it is down. */
            k_work_cancel_delayable(&layer_disable_works[layer]);
        } else if (data->state.timeout_ms > 0) {
            /* ...and give it the full time again once it is let go. */
            k_work_reschedule(&layer_disable_works[layer], K_MSEC(data->state.timeout_ms));
        }
    }

    k_mutex_unlock(&data->lock);

    return ZMK_EV_EVENT_BUBBLE;
}

static int handle_keycode_state_changed(const struct device *dev, const zmk_event_t *eh) {
    const struct zmk_keycode_state_changed *ev = as_zmk_keycode_state_changed(eh);
    if (!ev->state) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    struct temp_layer_data *data = (struct temp_layer_data *)dev->data;

    int ret = k_mutex_lock(&data->lock, K_FOREVER);
    if (ret < 0) {
        return ret;
    }

    LOG_DBG("Setting last_tapped_timestamp to: %d", ev->timestamp);
    data->state.last_tapped_timestamp = ev->timestamp;

    ret = k_mutex_unlock(&data->lock);
    if (ret < 0) {
        return ret;
    }

    return ZMK_EV_EVENT_BUBBLE;
}

static int handle_state_changed_dispatcher(const struct device *dev, const zmk_event_t *eh) {
    if (as_zmk_layer_state_changed(eh) != NULL) {
        LOG_DBG("Dispatching handle_layer_state_changed");
        return handle_layer_state_changed(dev, eh);
    } else if (as_zmk_position_state_changed(eh) != NULL) {
        LOG_DBG("Dispatching handle_position_state_changed");
        return handle_position_state_changed(dev, eh);
    } else if (as_zmk_keycode_state_changed(eh) != NULL) {
        LOG_DBG("Dispatching handle_keycode_state_changed");
        return handle_keycode_state_changed(dev, eh);
    }

    return ZMK_EV_EVENT_BUBBLE;
}

#define DISPATCH_EVENT(inst)                                                                       \
    {                                                                                              \
        int err = handle_state_changed_dispatcher(DEVICE_DT_INST_GET(inst), eh);                   \
        if (err < 0) {                                                                             \
            return err;                                                                            \
        }                                                                                          \
    }

static int handle_event_dispatcher(const zmk_event_t *eh) {
    DT_INST_FOREACH_STATUS_OKAY(DISPATCH_EVENT)

    return 0;
}

/* Driver Implementation */
static int temp_layer_handle_event(const struct device *dev, struct input_event *event,
                                   uint32_t param1, uint32_t param2,
                                   struct zmk_input_processor_state *state) {
    if (param1 >= MAX_LAYERS) {
        LOG_ERR("Invalid layer index: %d", param1);
        return -EINVAL;
    }

#if IS_ENABLED(CONFIG_KOBITOKEY_BALL)
    /* Which layer and for how long are set from the settings page (kc_ball). */
    const struct kobitokey_ball_global *g = kobitokey_ball_global_get();
    if (g->auto_layer < 0) {
        return ZMK_INPUT_PROC_CONTINUE;
    }
    /* With kc_ball, param1 is the ball (0 right, 1 left): only a ball that
     * moves the cursor on the base layer brings the layer in, so the left
     * ball scrolling does not, and it does once the page makes it a cursor. */
    if (param1 >= KOBITOKEY_BALL_SIDES || !base_cursor(param1)) {
        return ZMK_INPUT_PROC_CONTINUE;
    }
    param1 = g->auto_layer;
    param2 = g->auto_ms;
#endif
    if (role_below(param1)) {
        return ZMK_INPUT_PROC_CONTINUE;
    }

    struct temp_layer_data *data = (struct temp_layer_data *)dev->data;

    int ret = k_mutex_lock(&data->lock, K_FOREVER);
    if (ret < 0) {
        return ret;
    }

    const struct temp_layer_config *cfg = dev->config;

    data->state.toggle_layer = param1;
    data->state.timeout_ms = param2;

    if (data->state.held_off) {
        const int64_t now = k_uptime_get();
        const bool rested = now - data->state.last_move >= cfg->require_prior_idle_ms;
        data->state.last_move = now;
        if (!rested) {
            k_mutex_unlock(&data->lock);
            return ZMK_INPUT_PROC_CONTINUE;
        }
        data->state.held_off = false;
    }

    if (!data->state.is_active &&
        !should_quick_tap(cfg, data->state.last_tapped_timestamp, k_uptime_get())) {
        struct layer_state_action action = {.layer = param1, .activate = true};

        int ret = k_msgq_put(&temp_layer_action_msgq, &action, K_MSEC(10));
        k_work_submit(&layer_action_work);
    }

    if (param2 > 0) {
        k_work_reschedule(&layer_disable_works[param1], K_MSEC(param2));
    }

    k_mutex_unlock(&data->lock);

    return ZMK_INPUT_PROC_CONTINUE;
}

static int temp_layer_init(const struct device *dev) {
    struct temp_layer_data *data = (struct temp_layer_data *)dev->data;
    k_mutex_init(&data->lock);

    for (int i = 0; i < MAX_LAYERS; i++) {
        k_work_init_delayable(&layer_disable_works[i], layer_disable_callback);
    }

    return 0;
}

/* Driver API */
static const struct zmk_input_processor_driver_api temp_layer_driver_api = {
    .handle_event = temp_layer_handle_event,
};

ZMK_LISTENER(kobitokey_auto_layer, handle_event_dispatcher);
ZMK_SUBSCRIPTION(kobitokey_auto_layer, zmk_layer_state_changed);
ZMK_SUBSCRIPTION(kobitokey_auto_layer, zmk_position_state_changed);
ZMK_SUBSCRIPTION(kobitokey_auto_layer, zmk_keycode_state_changed);

/* Device Instantiation */
#define TEMP_LAYER_INST(n)                                                                         \
    static struct temp_layer_data processor_temp_layer_data_##n = {};                              \
    static const struct temp_layer_config processor_temp_layer_config_##n = {                      \
        .require_prior_idle_ms = DT_INST_PROP_OR(n, require_prior_idle_ms, 0),                     \
    };                                                                                             \
    DEVICE_DT_INST_DEFINE(n, temp_layer_init, NULL, &processor_temp_layer_data_##n,                \
                          &processor_temp_layer_config_##n, POST_KERNEL,                           \
                          CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &temp_layer_driver_api);

DT_INST_FOREACH_STATUS_OKAY(TEMP_LAYER_INST)
