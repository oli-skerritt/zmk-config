/*
 * &bat_report: types each half's battery level, e.g. "L 82% R 76%".
 *
 * Runs on the central (the dongle, or the left half in the direct setup).
 * Peripheral levels come from ZMK's split battery fetching. A level that
 * isn't known yet types "?".
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_behavior_battery_report

#include <stdio.h>

#include <zephyr/device.h>
#include <zephyr/kernel.h>

#include <drivers/behavior.h>
#include <zmk/behavior.h>
#include <zmk/split/central.h>

#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
#include <zmk/battery.h>
#endif

#include "report_common.h"

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

/* Returns 1-100, or 0 if unknown */
static uint8_t peripheral_level(uint8_t source) {
    uint8_t level = 0;
    if (source == REPORT_UNKNOWN_SOURCE ||
        zmk_split_central_get_peripheral_battery_level(source, &level) < 0) {
        return 0;
    }
    return level;
}

static void format_level(char *buf, size_t size, uint8_t level) {
    if (level == 0) {
        snprintf(buf, size, "?");
    } else {
        snprintf(buf, size, "%u%%", level);
    }
}

static int on_battery_report_pressed(struct zmk_behavior_binding *binding,
                                     struct zmk_behavior_binding_event event) {
    uint8_t left_source, right_source;
    report_get_sources(&left_source, &right_source);

#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
    // Direct setup: this device is the left half
    uint8_t left_level = zmk_battery_state_of_charge();
#else
    uint8_t left_level = peripheral_level(left_source);
#endif

    char left[8], right[8], text[24];
    format_level(left, sizeof(left), left_level);
    format_level(right, sizeof(right), peripheral_level(right_source));
    snprintf(text, sizeof(text), "L %s R %s", left, right);
    report_type(text);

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
