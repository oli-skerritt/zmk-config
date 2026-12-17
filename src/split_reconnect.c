/*
 * Keeps a disconnected keyboard half trying to reach the central.
 *
 * ZMK v0.3 makes a single attempt to restart advertising when a half loses its
 * central (e.g. the dongle is unplugged). A half only has room for one
 * connection, so if the old one hasn't been fully released yet that attempt
 * fails, and the half stays unreachable until it is reset. This asks ZMK to
 * start advertising again every few seconds while disconnected. If the half is
 * already advertising, Zephyr rejects the request (-EALREADY) and carries on.
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/init.h>
#include <zephyr/kernel.h>

#include <zmk/split/transport/peripheral.h>

#define RETRY_INTERVAL K_SECONDS(5)

/* zmk/app/src/split/bluetooth/peripheral.c (no public header) */
extern struct zmk_split_transport_peripheral *zmk_split_transport_peripheral_bt(void);

static void retry_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(retry_work, retry_work_handler);

static void retry_work_handler(struct k_work *work) {
    const struct zmk_split_transport_peripheral *bt = zmk_split_transport_peripheral_bt();
    struct zmk_split_transport_status status = bt->api->get_status();

    // Not enabled means ZMK hasn't finished starting Bluetooth yet
    if (status.enabled &&
        status.connections == ZMK_SPLIT_TRANSPORT_CONNECTIONS_STATUS_DISCONNECTED) {
        bt->api->set_enabled(true);
    }

    k_work_schedule(&retry_work, RETRY_INTERVAL);
}

static int split_reconnect_init(void) {
    k_work_schedule(&retry_work, RETRY_INTERVAL);
    return 0;
}

SYS_INIT(split_reconnect_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
