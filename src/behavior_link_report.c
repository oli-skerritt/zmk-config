/*
 * &link_report: types the signal strength of each half as received by the
 * central, and how often it has disconnected since the central started, e.g.
 * "L -58dBm 0 drops R -81dBm 3 drops".
 *
 * Signal strength is averaged over about two seconds, because an idle half
 * only sends a packet every ~230 ms and readings vary from one radio channel
 * to the next. Drops include a half going to sleep. In the direct setup the
 * left half is the central, so only R is typed.
 *
 * The reading comes straight from the Bluetooth controller, which lives in
 * the same firmware image: no HCI round trip, so nothing here can block
 * ZMK's work queue or time out.
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_behavior_link_report

#include <stdio.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>

#include <drivers/behavior.h>
#include <zmk/behavior.h>
#include <zmk/ble.h>
#include <zmk/split/central.h>

#include "report_common.h"

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

/*
 * Zephyr's software link layer (subsys/bluetooth/controller/ll_sw/ull_conn.c,
 * built with CONFIG_BT_CTLR_CONN_RSSI). Returns an HCI status (0 = ok) and the
 * RSSI of the latest packet received on the connection as a positive number
 * of dB below 0 dBm, or 127 when no reading is available.
 */
extern uint8_t ll_rssi_get(uint16_t handle, uint8_t *rssi);

#define SAMPLE_COUNT 20
#define SAMPLE_INTERVAL_MS 100
#define RSSI_UNAVAILABLE 127

struct link_stats {
    int rssi_sum;
    int rssi_count;
    uint32_t drops;
};

static struct link_stats links[ZMK_SPLIT_BLE_PERIPHERAL_COUNT];
static int samples_left;

/* Returns the stats for a connection to a half, or NULL for anything else */
static struct link_stats *link_for_conn(struct bt_conn *conn) {
    struct bt_conn_info info;
    if (bt_conn_get_info(conn, &info) < 0 || info.role != BT_CONN_ROLE_CENTRAL) {
        return NULL;
    }

    // ZMK stores each half's address before connecting to it, so for a
    // central-role connection this only looks the address up: the slot it
    // returns is the same number the split code uses as the event source.
    int source = zmk_ble_put_peripheral_addr(bt_conn_get_dst(conn));
    if (source < 0 || source >= ZMK_SPLIT_BLE_PERIPHERAL_COUNT) {
        return NULL;
    }
    return &links[source];
}

static void link_disconnected(struct bt_conn *conn, uint8_t reason) {
    // A connection that never got established isn't a drop
    if (reason == BT_HCI_ERR_CONN_FAIL_TO_ESTAB) {
        return;
    }

    struct link_stats *link = link_for_conn(conn);
    if (link != NULL) {
        link->drops++;
    }
}

BT_CONN_CB_DEFINE(link_report_conn_callbacks) = {
    .disconnected = link_disconnected,
};

/* Latest reading in dBm, or 0 if none is available */
static int read_rssi_dbm(struct bt_conn *conn) {
    uint16_t handle;
    if (bt_hci_get_conn_handle(conn, &handle) < 0) {
        return 0;
    }

    uint8_t rssi;
    // 0 means no packet has been measured yet
    if (ll_rssi_get(handle, &rssi) != 0 || rssi == 0 || rssi >= RSSI_UNAVAILABLE) {
        return 0;
    }
    return -(int)rssi;
}

static void sample_conn(struct bt_conn *conn, void *data) {
    struct link_stats *link = link_for_conn(conn);
    if (link == NULL) {
        return;
    }

    int dbm = read_rssi_dbm(conn);
    if (dbm != 0) {
        link->rssi_sum += dbm;
        link->rssi_count++;
    }
}

static void format_link(char *buf, size_t size, uint8_t source) {
    if (source >= ZMK_SPLIT_BLE_PERIPHERAL_COUNT) {
        snprintf(buf, size, "?");
        return;
    }

    const struct link_stats *link = &links[source];
    if (link->rssi_count == 0) {
        snprintf(buf, size, "? %u drops", (unsigned int)link->drops);
    } else {
        snprintf(buf, size, "%ddBm %u drops", link->rssi_sum / link->rssi_count,
                 (unsigned int)link->drops);
    }
}

static void sample_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(sample_work, sample_work_handler);

static void sample_work_handler(struct k_work *work) {
    bt_conn_foreach(BT_CONN_TYPE_LE, sample_conn, NULL);

    if (--samples_left > 0) {
        k_work_schedule(&sample_work, K_MSEC(SAMPLE_INTERVAL_MS));
        return;
    }

    uint8_t left_source, right_source;
    report_get_sources(&left_source, &right_source);

    char right[28], text[64];
    format_link(right, sizeof(right), right_source);

    if (ZMK_SPLIT_BLE_PERIPHERAL_COUNT == 1) {
        snprintf(text, sizeof(text), "R %s", right);
    } else {
        char left[28];
        format_link(left, sizeof(left), left_source);
        snprintf(text, sizeof(text), "L %s R %s", left, right);
    }
    report_type(text);
}

static int on_link_report_pressed(struct zmk_behavior_binding *binding,
                                  struct zmk_behavior_binding_event event) {
    if (samples_left > 0 || report_is_typing()) {
        return ZMK_BEHAVIOR_OPAQUE;
    }

    for (int i = 0; i < ZMK_SPLIT_BLE_PERIPHERAL_COUNT; i++) {
        links[i].rssi_sum = 0;
        links[i].rssi_count = 0;
    }
    samples_left = SAMPLE_COUNT;
    k_work_schedule(&sample_work, K_NO_WAIT);

    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_link_report_released(struct zmk_behavior_binding *binding,
                                   struct zmk_behavior_binding_event event) {
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api behavior_link_report_driver_api = {
    .binding_pressed = on_link_report_pressed,
    .binding_released = on_link_report_released,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .get_parameter_metadata = zmk_behavior_get_empty_param_metadata,
#endif
};

BEHAVIOR_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL,
                        CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &behavior_link_report_driver_api);

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
