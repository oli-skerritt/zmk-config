/*
 * Records why this half last started, including which key row woke it from
 * deep sleep, and lets the dongle read it over Bluetooth. The dongle passes it
 * on to tools/sofle_status.pyw (see src/status_serial.c).
 *
 * The nRF52 keeps two records through deep sleep: RESETREAS says why the chip
 * started, and LATCH which pins triggered. Both are read before the key matrix
 * is set up, then cleared so the next start is recorded afresh.
 *
 * SPDX-License-Identifier: MIT
 */

#include <soc.h>

#include <zephyr/bluetooth/gatt.h>
#include <zephyr/devicetree.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>

#include "wake_report.h"

#define KSCAN_NODE DT_CHOSEN(zmk_kscan)

BUILD_ASSERT(DT_PROP_LEN(KSCAN_NODE, row_gpios) <= 8, "Too many key rows for wake_record.rows");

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

static struct wake_record record;

static int wake_report_capture(void) {
    record.reset_reason = NRF_POWER->RESETREAS;
    record.latch0 = NRF_P0->LATCH;
    record.latch1 = NRF_P1->LATCH;
#if IS_ENABLED(CONFIG_ZMK_SLEEP)
    record.sleep_s = MIN(CONFIG_ZMK_IDLE_SLEEP_TIMEOUT / 1000, UINT16_MAX);
#endif

    for (int i = 0; i < ARRAY_SIZE(rows); i++) {
        uint32_t latch = rows[i].port == 0 ? record.latch0 : record.latch1;
        if (latch & BIT(rows[i].pin)) {
            record.rows |= BIT(i);
        }
    }

    // Writing a 1 clears that bit
    NRF_POWER->RESETREAS = record.reset_reason;
    NRF_P0->LATCH = record.latch0;
    NRF_P1->LATCH = record.latch1;
    return 0;
}

SYS_INIT(wake_report_capture, PRE_KERNEL_1, 0);

static ssize_t read_record(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                           uint16_t len, uint16_t offset) {
    struct wake_record now = record;
    now.uptime_s = k_uptime_get() / 1000;
    return bt_gatt_attr_read(conn, attr, buf, len, offset, &now, sizeof(now));
}

BT_GATT_SERVICE_DEFINE(wake_report_svc,
                       BT_GATT_PRIMARY_SERVICE(BT_UUID_DECLARE_128(WAKE_REPORT_SERVICE_UUID)),
                       BT_GATT_CHARACTERISTIC(BT_UUID_DECLARE_128(WAKE_REPORT_RECORD_UUID),
                                              BT_GATT_CHRC_READ, BT_GATT_PERM_READ_ENCRYPT,
                                              read_record, NULL, NULL), );
