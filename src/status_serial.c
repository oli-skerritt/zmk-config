/*
 * Sends the state of each half over a USB serial port on the dongle, for
 * tools/sofle_status.pyw to show. Every 5 seconds, and straight away when a
 * half connects or disconnects, it writes one line per half:
 *
 *   S <uptime s> <slot> <side L/R/?> <connected 0/1> <signal dBm, 0 = none>
 *     <battery %, -1 = unknown> <drops> <seconds since a key on that half, -1 = none>
 *
 * For a connected half that records why it started (src/wake_report.c), also:
 *
 *   W <uptime s> <slot> <side> <reset reason, hex> <key rows, hex>
 *     <port 0 pins, hex> <port 1 pins, hex> <sleeps after s> <half's uptime s>
 *
 * Writing never blocks: if nothing on the computer is reading, the USB
 * serial driver discards the oldest data.
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <string.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>

#include <zmk/ble.h>
#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/split/central.h>

#include "report_common.h"
#include "wake_report.h"

#define REPORT_INTERVAL_MS 5000
#define SAMPLE_INTERVAL_MS 500
#define RSSI_UNAVAILABLE 127

/* Wait for encryption and ZMK's own setup before reading the wake record */
#define WAKE_READ_DELAY_MS 3000
#define WAKE_READ_TRIES 4

/* See behavior_link_report.c */
extern uint8_t ll_rssi_get(uint16_t handle, uint8_t *rssi);

static const struct device *const uart = DEVICE_DT_GET(DT_NODELABEL(status_uart));

struct half_state {
    bool connected;
    uint32_t drops;
    int rssi_sum;
    int rssi_count;
    int64_t last_key_ms; // 0 = no key seen yet

    struct bt_gatt_read_params wake_read;
    bool wake_reading; // a read is under way and owns wake_read
    int wake_tries_left;
    int64_t wake_try_ms;  // when to try reading the record next
    int64_t wake_read_ms; // when the record was read
    bool wake_valid;
    struct wake_record wake;
};

static struct half_state halves[ZMK_SPLIT_BLE_PERIPHERAL_COUNT];
static int64_t next_report_ms;

/* Slot number of a connection to a half, or -1 for anything else */
static int slot_for_conn(struct bt_conn *conn) {
    struct bt_conn_info info;
    if (bt_conn_get_info(conn, &info) < 0 || info.role != BT_CONN_ROLE_CENTRAL) {
        return -1;
    }

    // Only looks the address up for halves that are already known (see
    // behavior_link_report.c)
    int slot = zmk_ble_put_peripheral_addr(bt_conn_get_dst(conn));
    if (slot < 0 || slot >= ZMK_SPLIT_BLE_PERIPHERAL_COUNT) {
        return -1;
    }
    return slot;
}

static const struct bt_uuid_128 wake_uuid = BT_UUID_INIT_128(WAKE_REPORT_RECORD_UUID);

static void tick_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(tick_work, tick_work_handler);

static void report_soon(void) {
    next_report_ms = 0;
    k_work_reschedule(&tick_work, K_MSEC(100));
}

static void on_connected(struct bt_conn *conn, uint8_t err) {
    int slot = slot_for_conn(conn);
    if (err || slot < 0) {
        return;
    }
    halves[slot].connected = true;
    halves[slot].wake_valid = false;
    halves[slot].wake_tries_left = WAKE_READ_TRIES;
    halves[slot].wake_try_ms = k_uptime_get() + WAKE_READ_DELAY_MS;
    report_soon();
}

static void on_disconnected(struct bt_conn *conn, uint8_t reason) {
    int slot = slot_for_conn(conn);
    if (slot < 0) {
        return;
    }
    if (halves[slot].connected) {
        halves[slot].drops++;
    }
    halves[slot].connected = false;
    halves[slot].wake_valid = false;
    halves[slot].wake_tries_left = 0;
    halves[slot].rssi_sum = 0;
    halves[slot].rssi_count = 0;
    report_soon();
}

BT_CONN_CB_DEFINE(status_serial_conn_callbacks) = {
    .connected = on_connected,
    .disconnected = on_disconnected,
};

static int status_position_listener(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);
    if (ev != NULL && ev->state && ev->source < ZMK_SPLIT_BLE_PERIPHERAL_COUNT) {
        halves[ev->source].last_key_ms = k_uptime_get();
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(status_serial, status_position_listener);
ZMK_SUBSCRIPTION(status_serial, zmk_position_state_changed);

static uint8_t on_wake_read(struct bt_conn *conn, uint8_t err, struct bt_gatt_read_params *params,
                            const void *data, uint16_t length) {
    struct half_state *h = CONTAINER_OF(params, struct half_state, wake_read);

    h->wake_reading = false;

    // On an error, the next try (if any is left) happens from the tick
    if (!err && data != NULL && length == sizeof(h->wake) && h->connected) {
        memcpy(&h->wake, data, sizeof(h->wake));
        h->wake_read_ms = k_uptime_get();
        h->wake_tries_left = 0;
        h->wake_valid = true;
        report_soon();
    }
    return BT_GATT_ITER_STOP;
}

static void read_wake_record(struct bt_conn *conn, struct half_state *h) {
    int64_t now = k_uptime_get();
    if (h->wake_reading || h->wake_valid || h->wake_tries_left <= 0 || now < h->wake_try_ms) {
        return;
    }
    h->wake_tries_left--;
    h->wake_try_ms = now + WAKE_READ_DELAY_MS;

    h->wake_read = (struct bt_gatt_read_params){
        .func = on_wake_read,
        .handle_count = 0, // read by UUID
        .by_uuid =
            {
                .start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE,
                .end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE,
                .uuid = &wake_uuid.uuid,
            },
    };
    h->wake_reading = true;
    if (bt_gatt_read(conn, &h->wake_read) < 0) {
        h->wake_reading = false;
    }
}

static void sample_conn(struct bt_conn *conn, void *data) {
    int slot = slot_for_conn(conn);
    uint16_t handle;
    uint8_t rssi;

    if (slot >= 0 && halves[slot].connected) {
        read_wake_record(conn, &halves[slot]);
    }

    if (slot < 0 || bt_hci_get_conn_handle(conn, &handle) < 0 ||
        ll_rssi_get(handle, &rssi) != 0 || rssi == 0 || rssi >= RSSI_UNAVAILABLE) {
        return;
    }
    halves[slot].rssi_sum -= rssi;
    halves[slot].rssi_count++;
}

static void write_str(const char *s) {
    while (*s) {
        uart_poll_out(uart, *s++);
    }
}

static void report(void) {
    uint8_t left, right;
    report_get_sources(&left, &right);
    int64_t now = k_uptime_get();

    for (int i = 0; i < ZMK_SPLIT_BLE_PERIPHERAL_COUNT; i++) {
        struct half_state *h = &halves[i];
        char side = i == left ? 'L' : i == right ? 'R' : '?';
        int rssi = h->rssi_count ? h->rssi_sum / h->rssi_count : 0;

        uint8_t level = 0;
        int battery = -1;
        if (h->connected && zmk_split_central_get_peripheral_battery_level(i, &level) == 0 &&
            level > 0) {
            battery = level;
        }

        long idle = h->last_key_ms ? (long)((now - h->last_key_ms) / 1000) : -1;

        char line[80];
        snprintf(line, sizeof(line), "S %lu %d %c %d %d %d %u %ld\r\n",
                 (unsigned long)(now / 1000), i, side, h->connected ? 1 : 0, rssi, battery,
                 (unsigned int)h->drops, idle);
        write_str(line);

        if (h->wake_valid) {
            unsigned long up = h->wake.uptime_s + (now - h->wake_read_ms) / 1000;
            snprintf(line, sizeof(line), "W %lu %d %c %lx %x %lx %lx %u %lu\r\n",
                     (unsigned long)(now / 1000), i, side, (unsigned long)h->wake.reset_reason,
                     h->wake.rows, (unsigned long)h->wake.latch0, (unsigned long)h->wake.latch1,
                     h->wake.sleep_s, up);
            write_str(line);
        }

        h->rssi_sum = 0;
        h->rssi_count = 0;
    }
}

static void tick_work_handler(struct k_work *work) {
    bt_conn_foreach(BT_CONN_TYPE_LE, sample_conn, NULL);

    int64_t now = k_uptime_get();
    if (now >= next_report_ms) {
        report();
        next_report_ms = now + REPORT_INTERVAL_MS;
    }
    k_work_reschedule(&tick_work, K_MSEC(SAMPLE_INTERVAL_MS));
}

static int status_serial_init(void) {
    if (!device_is_ready(uart)) {
        return -ENODEV;
    }
    k_work_schedule(&tick_work, K_SECONDS(2));
    return 0;
}

SYS_INIT(status_serial_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
