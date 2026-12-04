/* Copyright (c) 2026, Canaan Bright Sight Co., Ltd
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */
#ifndef __K230_WDT_H__
#define __K230_WDT_H__

#include <stdbool.h>
#include <stdint.h>

#define K230_WDT0 0U
#define K230_WDT1 1U

/* Enable clock, program reset-only timeout, and start the DesignWare WDT */
int  k230_wdt_arm(unsigned int id, uint16_t timeout_sec);

/* Refresh an active WDT counter */
void k230_wdt_feed(unsigned int id);

/* Attempt to disable WDT via RMU peripheral soft-reset */
void k230_wdt_stop(unsigned int id);

/* Query whether WDT CR.EN is currently set */
bool k230_wdt_is_enabled(unsigned int id);

#endif /* __K230_WDT_H__ */
