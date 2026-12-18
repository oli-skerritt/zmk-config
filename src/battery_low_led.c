/*
 * Blink the controller's blue LED while the battery is low, and optionally
 * give a short blink every few seconds while awake (to show it isn't asleep).
 *
 * Runs independently on each half of a split keyboard, using that half's
 * own battery reading. The LED is forced off before deep sleep, because
 * GPIO outputs keep their state while the chip is powered off.
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>

#include <zmk/event_manager.h>
#include <zmk/activity.h>
#include <zmk/events/activity_state_changed.h>
#include <zmk/events/battery_state_changed.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define LED_NODE DT_NODELABEL(blue_led)

#if !DT_NODE_EXISTS(LED_NODE)
#error "battery_low_led: no 'blue_led' devicetree node on this board"
#endif

BUILD_ASSERT(CONFIG_BATTERY_LOW_LED_ON_MS < CONFIG_BATTERY_LOW_LED_PERIOD_MS,
             "BATTERY_LOW_LED_ON_MS must be shorter than BATTERY_LOW_LED_PERIOD_MS");

#if IS_ENABLED(CONFIG_BATTERY_LOW_LED_AWAKE_BLINK)
BUILD_ASSERT(CONFIG_BATTERY_LOW_LED_AWAKE_ON_MS < CONFIG_BATTERY_LOW_LED_AWAKE_PERIOD_MS,
             "BATTERY_LOW_LED_AWAKE_ON_MS must be shorter than BATTERY_LOW_LED_AWAKE_PERIOD_MS");
#define AWAKE_BLINK true
#define AWAKE_ON_MS CONFIG_BATTERY_LOW_LED_AWAKE_ON_MS
#define AWAKE_PERIOD_MS CONFIG_BATTERY_LOW_LED_AWAKE_PERIOD_MS
#else
#define AWAKE_BLINK false
#define AWAKE_ON_MS 0
#define AWAKE_PERIOD_MS 0
#endif

static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(LED_NODE, gpios);

static bool led_ready;
static bool battery_low;
static bool sleeping;
static bool led_on;

static void led_set(bool on) {
    led_on = on;
    if (led_ready) {
        gpio_pin_set_dt(&led, on ? 1 : 0);
    }
}

static void blink_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(blink_work, blink_work_handler);

static void blink_work_handler(struct k_work *work) {
    if (sleeping || !led_ready || !(battery_low || AWAKE_BLINK)) {
        led_set(false);
        return;
    }

    // Low battery: longer, slower blink. Otherwise the short "awake" blink.
    uint32_t on_ms = battery_low ? CONFIG_BATTERY_LOW_LED_ON_MS : AWAKE_ON_MS;
    uint32_t period_ms = battery_low ? CONFIG_BATTERY_LOW_LED_PERIOD_MS : AWAKE_PERIOD_MS;

    if (led_on) {
        led_set(false);
        k_work_schedule(&blink_work, K_MSEC(period_ms - on_ms));
    } else {
        led_set(true);
        k_work_schedule(&blink_work, K_MSEC(on_ms));
    }
}

static void handle_battery(uint8_t soc) {
    bool was_low = battery_low;

    if (soc < CONFIG_BATTERY_LOW_LED_THRESHOLD) {
        battery_low = true;
    } else if (soc >= CONFIG_BATTERY_LOW_LED_THRESHOLD + CONFIG_BATTERY_LOW_LED_HYSTERESIS) {
        battery_low = false;
    }

    if (battery_low != was_low) {
        LOG_INF("Battery %u%%, low-battery LED %s", soc, battery_low ? "on" : "off");
        // Start blinking now, or let the handler switch the LED off.
        k_work_reschedule(&blink_work, K_NO_WAIT);
    }
}

static void handle_activity(enum zmk_activity_state state) {
    if (state == ZMK_ACTIVITY_SLEEP) {
        // Called synchronously just before the chip powers off.
        sleeping = true;
        k_work_cancel_delayable(&blink_work);
        led_set(false);
    } else if (sleeping) {
        sleeping = false;
        k_work_reschedule(&blink_work, K_NO_WAIT);
    }
}

static int battery_low_led_listener(const zmk_event_t *eh) {
    const struct zmk_battery_state_changed *bat = as_zmk_battery_state_changed(eh);
    if (bat != NULL) {
        handle_battery(bat->state_of_charge);
        return ZMK_EV_EVENT_BUBBLE;
    }

    const struct zmk_activity_state_changed *act = as_zmk_activity_state_changed(eh);
    if (act != NULL) {
        handle_activity(act->state);
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(battery_low_led, battery_low_led_listener);
ZMK_SUBSCRIPTION(battery_low_led, zmk_battery_state_changed);
ZMK_SUBSCRIPTION(battery_low_led, zmk_activity_state_changed);

static int battery_low_led_init(void) {
    if (!gpio_is_ready_dt(&led)) {
        LOG_ERR("battery_low_led: LED GPIO not ready");
        return -ENODEV;
    }

    int rc = gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);
    if (rc < 0) {
        LOG_ERR("battery_low_led: failed to configure LED (%d)", rc);
        return rc;
    }

    led_ready = true;

    // Start the awake blink, or a low-battery blink if a reading arrived early.
    if (battery_low || AWAKE_BLINK) {
        k_work_reschedule(&blink_work, K_NO_WAIT);
    }

    return 0;
}

SYS_INIT(battery_low_led_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
