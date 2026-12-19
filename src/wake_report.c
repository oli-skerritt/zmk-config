/*
 * Test builds only (CONFIG_WAKE_REPORT): blinks why this half last started,
 * to find out what wakes it from deep sleep.
 *
 * While awake, the blue LED repeats one long flash, then a number of short ones:
 *   1-5  woken by key row 1-5 (1 = number row, 5 = thumb keys and knob press).
 *        Several rows are blinked one after another, with a pause in between.
 *   6    woken from sleep, but not by a key row
 *   7    woken by USB power
 *   8    started after losing power
 *   9    restarted some other way (reset button, flashing, crash)
 *
 * The nRF52 keeps two records through deep sleep: RESETREAS says why the chip
 * started, and LATCH which pins triggered. Both are read before the key matrix
 * is set up, then cleared so the next start is recorded afresh.
 *
 * SPDX-License-Identifier: MIT
 */

#include <soc.h>

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>

#include <zmk/activity.h>
#include <zmk/event_manager.h>
#include <zmk/events/activity_state_changed.h>

#define KSCAN_NODE DT_CHOSEN(zmk_kscan)
#define ROW_COUNT DT_PROP_LEN(KSCAN_NODE, row_gpios)

#define CODE_OTHER_PIN 6
#define CODE_USB 7
#define CODE_POWER_LOST 8
#define CODE_OTHER_RESET 9

#define LONG_MS 2000
#define SHORT_MS 200
#define GAP_MS 300
#define GROUP_GAP_MS 1500
#define REPEAT_GAP_MS 3000

BUILD_ASSERT(ROW_COUNT < CODE_OTHER_PIN, "Too many key rows for the blink codes");

struct row_pin {
    uint8_t port;
    uint8_t pin;
};

#define ROW_PIN(node, prop, idx)                                                                   \
    {                                                                                              \
        .port = DT_PROP(DT_GPIO_CTLR_BY_IDX(node, prop, idx), port),                               \
        .pin = DT_GPIO_PIN_BY_IDX(node, prop, idx),                                                \
    },

static const struct row_pin rows[] = {DT_FOREACH_PROP_ELEM(KSCAN_NODE, row_gpios, ROW_PIN)};

static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(DT_NODELABEL(blue_led), gpios);

static uint32_t reset_reason;
static uint32_t latched[2];

/* On/off times in ms, starting with on. Longest: the long flash + rows 1-5. */
static uint16_t pattern[2 + 2 * (1 + 2 + 3 + 4 + 5)];
static size_t pattern_len;
static size_t pattern_pos;
static bool sleeping;

static int wake_report_capture(void) {
    reset_reason = NRF_POWER->RESETREAS;
    latched[0] = NRF_P0->LATCH;
    latched[1] = NRF_P1->LATCH;

    // Writing a 1 clears that bit
    NRF_POWER->RESETREAS = reset_reason;
    NRF_P0->LATCH = latched[0];
    NRF_P1->LATCH = latched[1];
    return 0;
}

SYS_INIT(wake_report_capture, PRE_KERNEL_1, 0);

static void add_code(int count) {
    for (int i = 0; i < count; i++) {
        pattern[pattern_len++] = SHORT_MS;
        pattern[pattern_len++] = i == count - 1 ? GROUP_GAP_MS : GAP_MS;
    }
}

static void build_pattern(void) {
    pattern[pattern_len++] = LONG_MS;
    pattern[pattern_len++] = GROUP_GAP_MS;

    if (reset_reason & POWER_RESETREAS_VBUS_Msk) {
        add_code(CODE_USB);
    } else if (reset_reason & POWER_RESETREAS_OFF_Msk) {
        bool any_row = false;
        for (int i = 0; i < ARRAY_SIZE(rows); i++) {
            if (latched[rows[i].port] & BIT(rows[i].pin)) {
                add_code(i + 1);
                any_row = true;
            }
        }
        if (!any_row) {
            add_code(CODE_OTHER_PIN);
        }
    } else if (reset_reason & (POWER_RESETREAS_NFC_Msk | POWER_RESETREAS_LPCOMP_Msk)) {
        add_code(CODE_OTHER_PIN);
    } else if (reset_reason == 0) {
        add_code(CODE_POWER_LOST);
    } else {
        add_code(CODE_OTHER_RESET);
    }

    pattern[pattern_len - 1] = REPEAT_GAP_MS;
}

static void blink_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(blink_work, blink_work_handler);

static void blink_work_handler(struct k_work *work) {
    if (sleeping) {
        gpio_pin_set_dt(&led, 0);
        return;
    }

    gpio_pin_set_dt(&led, pattern_pos % 2 == 0);
    k_work_schedule(&blink_work, K_MSEC(pattern[pattern_pos]));
    pattern_pos = (pattern_pos + 1) % pattern_len;
}

static int wake_report_listener(const zmk_event_t *eh) {
    const struct zmk_activity_state_changed *ev = as_zmk_activity_state_changed(eh);
    if (ev == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    if (ev->state == ZMK_ACTIVITY_SLEEP) {
        // The LED pin keeps its state through deep sleep, so switch it off
        sleeping = true;
        k_work_cancel_delayable(&blink_work);
        gpio_pin_set_dt(&led, 0);
    } else if (sleeping) {
        sleeping = false;
        pattern_pos = 0;
        k_work_reschedule(&blink_work, K_NO_WAIT);
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(wake_report, wake_report_listener);
ZMK_SUBSCRIPTION(wake_report, zmk_activity_state_changed);

static int wake_report_init(void) {
    if (!gpio_is_ready_dt(&led)) {
        return -ENODEV;
    }

    int err = gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);
    if (err < 0) {
        return err;
    }

    build_pattern();
    k_work_schedule(&blink_work, K_SECONDS(1));
    return 0;
}

SYS_INIT(wake_report_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
