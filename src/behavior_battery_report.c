/*
 * &bat_report: types each half's battery level, e.g. "L 82% R 76%".
 *
 * Runs on the central (the dongle, or the left half in the direct setup).
 * Peripheral levels come from ZMK's split battery fetching. Which peripheral
 * is which half is learned from the key positions each one sends, so after
 * pressing any key on each half (e.g. holding Lower + Raise to reach the
 * Adjust layer) both are known. A level that isn't known yet types "?".
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_behavior_battery_report

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <drivers/behavior.h>
#include <zmk/behavior.h>
#include <zmk/event_manager.h>
#include <zmk/events/keycode_state_changed.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/split/central.h>

#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
#include <zmk/battery.h>
#endif

// Last: defines single-letter macros such as L and R
#include <dt-bindings/zmk/keys.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

#define TAP_MS 30
#define WAIT_MS 15
#define MAX_KEYS 24
#define UNKNOWN_SOURCE UINT8_MAX

/*
 * Sofle key positions that belong to the left half, matching the binding
 * order in config/sofle.keymap: rows of 12, 12, 12, 14 (incl. the two knob
 * presses) and 10 thumb keys.
 */
static bool is_left_position(uint32_t pos) {
    if (pos < 36) {
        return (pos % 12) < 6;
    }
    if (pos < 50) {
        return pos <= 42; // 36-41 keys, 42 left knob press
    }
    return pos <= 54; // left thumb keys 50-54
}

static uint8_t left_source = UNKNOWN_SOURCE;
static uint8_t right_source = UNKNOWN_SOURCE;

static int battery_report_position_listener(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);
    if (ev == NULL || !ev->state || ev->source == ZMK_POSITION_STATE_CHANGE_SOURCE_LOCAL) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    if (is_left_position(ev->position)) {
        left_source = ev->source;
    } else {
        right_source = ev->source;
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(battery_report_pos, battery_report_position_listener);
ZMK_SUBSCRIPTION(battery_report_pos, zmk_position_state_changed);

/* Returns 1-100, or -1 if unknown */
static int peripheral_level(uint8_t source) {
    uint8_t level;
    if (source == UNKNOWN_SOURCE ||
        zmk_split_central_get_peripheral_battery_level(source, &level) < 0 || level == 0) {
        return -1;
    }
    return level;
}

static uint32_t keys[MAX_KEYS];
static int key_count;
static int key_index;
static bool key_down;
static bool typing;

static void add_key(uint32_t key) {
    if (key_count < MAX_KEYS) {
        keys[key_count++] = key;
    }
}

static void add_level(int level) {
    static const uint32_t digits[] = {N0, N1, N2, N3, N4, N5, N6, N7, N8, N9};

    if (level < 0) {
        add_key(QMARK);
        return;
    }
    if (level >= 100) {
        add_key(N1);
        add_key(N0);
        add_key(N0);
    } else {
        if (level >= 10) {
            add_key(digits[level / 10]);
        }
        add_key(digits[level % 10]);
    }
    add_key(PRCNT);
}

static void type_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(type_work, type_work_handler);

static void type_work_handler(struct k_work *work) {
    if (key_index >= key_count) {
        typing = false;
        return;
    }

    uint32_t key = keys[key_index];
    if (!key_down) {
        raise_zmk_keycode_state_changed_from_encoded(key, true, k_uptime_get());
        key_down = true;
        k_work_schedule(&type_work, K_MSEC(TAP_MS));
    } else {
        raise_zmk_keycode_state_changed_from_encoded(key, false, k_uptime_get());
        key_down = false;
        key_index++;
        k_work_schedule(&type_work, K_MSEC(WAIT_MS));
    }
}

static int on_battery_report_pressed(struct zmk_behavior_binding *binding,
                                     struct zmk_behavior_binding_event event) {
    if (typing) {
        return ZMK_BEHAVIOR_OPAQUE;
    }

    int left, right;

#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
    // Direct setup: this device is the left half, the right half is the only peripheral
    left = zmk_battery_state_of_charge();
    if (left == 0) {
        left = -1;
    }
    right = peripheral_level(right_source != UNKNOWN_SOURCE ? right_source : 0);
#else
    // Dongle setup: both halves are peripherals
    uint8_t ls = left_source;
    uint8_t rs = right_source;
    if (ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT == 2) {
        if (ls == UNKNOWN_SOURCE && rs != UNKNOWN_SOURCE) {
            ls = 1 - rs;
        } else if (rs == UNKNOWN_SOURCE && ls != UNKNOWN_SOURCE) {
            rs = 1 - ls;
        }
    }
    left = peripheral_level(ls);
    right = peripheral_level(rs);
#endif

    LOG_INF("Battery report: left %d, right %d", left, right);

    key_count = 0;
    add_key(LS(L));
    add_key(SPACE);
    add_level(left);
    add_key(SPACE);
    add_key(LS(R));
    add_key(SPACE);
    add_level(right);

    key_index = 0;
    key_down = false;
    typing = true;
    k_work_schedule(&type_work, K_NO_WAIT);

    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_battery_report_released(struct zmk_behavior_binding *binding,
                                      struct zmk_behavior_binding_event event) {
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api behavior_battery_report_driver_api = {
    .binding_pressed = on_battery_report_pressed,
    .binding_released = on_battery_report_released,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .get_parameter_metadata = zmk_behavior_get_empty_param_metadata,
#endif
};

BEHAVIOR_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL,
                        CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &behavior_battery_report_driver_api);

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
