/*
 * Shared by the &bat_report and &link_report keys.
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#define REPORT_UNKNOWN_SOURCE UINT8_MAX

/*
 * Split peripheral number of each half, or REPORT_UNKNOWN_SOURCE. In the
 * direct setup the left half is the central, so its source is always unknown.
 */
void report_get_sources(uint8_t *left, uint8_t *right);

/* True while a report is being typed */
bool report_is_typing(void);

/* Types text. Supports letters, digits, space, '-', '%' and '?'. */
void report_type(const char *text);
