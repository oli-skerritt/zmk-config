/*
 * Shared by the halves (src/wake_report.c), which record why they last
 * started, and the dongle (src/status_serial.c), which reads that record.
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdint.h>

#include <zephyr/bluetooth/uuid.h>
#include <zephyr/toolchain.h>

#define WAKE_REPORT_SERVICE_UUID                                                                   \
    BT_UUID_128_ENCODE(0x7d3a1c50, 0x52f4, 0x4b0e, 0x9a6d, 0x2f1e8c4b7a01)
#define WAKE_REPORT_RECORD_UUID                                                                    \
    BT_UUID_128_ENCODE(0x7d3a1c51, 0x52f4, 0x4b0e, 0x9a6d, 0x2f1e8c4b7a01)

/*
 * At most 19 bytes, so it always fits in a single Bluetooth response. Sent as
 * is: both ends are little-endian nRF52s.
 */
struct wake_record {
    uint32_t reset_reason; // RESETREAS: why the chip started, 0 = power was lost
    uint32_t latch0;       // pins on port 0 that triggered a wake-up
    uint32_t latch1;       // same for port 1
    uint32_t uptime_s;     // seconds since this half started
    uint16_t sleep_s;      // sleeps after this many idle seconds, 0 = never
    uint8_t rows;          // key rows that triggered, bit 0 = number row
} __packed;

BUILD_ASSERT(sizeof(struct wake_record) <= 19, "wake_record must fit in one response");
