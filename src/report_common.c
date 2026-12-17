/*
 * Shared by the &bat_report and &link_report keys: works out which split
 * peripheral is which half, and types text as key presses.
 *
 * Which peripheral is which half is learned from the key positions each one
 * sends, so holding Lower + Raise to reach the Adjust layer identifies both.
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/kernel.h>

#include <zmk/event_manager.h>
#include <zmk/events/keycode_state_changed.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/split/central.h>

#include "report_common.h"

// Last: defines single-letter macros such as A and L
#include <dt-bindings/zmk/keys.h>

#define TAP_MS 30
#define WAIT_MS 15
#define MAX_TEXT 64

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

static uint8_t left_source = REPORT_UNKNOWN_SOURCE;
static uint8_t right_source = REPORT_UNKNOWN_SOURCE;

static int report_position_listener(const zmk_event_t *eh) {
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

ZMK_LISTENER(report_position, report_position_listener);
ZMK_SUBSCRIPTION(report_position, zmk_position_state_changed);

void report_get_sources(uint8_t *left, uint8_t *right) {
    *left = left_source;
    *right = right_source;

    if (ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT == 1) {
        // Direct setup: the right half is the only peripheral
        *right = 0;
    } else if (ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT == 2) {
        if (*left == REPORT_UNKNOWN_SOURCE && *right != REPORT_UNKNOWN_SOURCE) {
            *left = 1 - *right;
        } else if (*right == REPORT_UNKNOWN_SOURCE && *left != REPORT_UNKNOWN_SOURCE) {
            *right = 1 - *left;
        }
    }
}

/* HID usages for letters and for 1-9 are consecutive */
static uint32_t char_to_key(char ch) {
    if (ch >= 'a' && ch <= 'z') {
        return A + (ch - 'a');
    }
    if (ch >= 'A' && ch <= 'Z') {
        return LS((A + (ch - 'A')));
    }
    if (ch >= '1' && ch <= '9') {
        return N1 + (ch - '1');
    }
    switch (ch) {
    case '0':
        return N0;
    case '-':
        return MINUS;
    case '%':
        return PRCNT;
    case '?':
        return QMARK;
    default:
        return SPACE;
    }
}

static char text_buf[MAX_TEXT];
static int text_index;
static bool key_down;
static bool typing;

static void type_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(type_work, type_work_handler);

static void type_work_handler(struct k_work *work) {
    char ch = text_buf[text_index];
    if (ch == '\0') {
        typing = false;
        return;
    }

    key_down = !key_down;
    raise_zmk_keycode_state_changed_from_encoded(char_to_key(ch), key_down, k_uptime_get());
    if (!key_down) {
        text_index++;
    }
    k_work_schedule(&type_work, K_MSEC(key_down ? TAP_MS : WAIT_MS));
}

bool report_is_typing(void) { return typing; }

void report_type(const char *text) {
    if (typing) {
        return;
    }

    int len = 0;
    while (len < MAX_TEXT - 1 && text[len] != '\0') {
        text_buf[len] = text[len];
        len++;
    }
    text_buf[len] = '\0';

    text_index = 0;
    key_down = false;
    typing = true;
    k_work_schedule(&type_work, K_NO_WAIT);
}
