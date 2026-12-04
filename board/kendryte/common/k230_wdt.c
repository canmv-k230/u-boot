/* Copyright (c) 2026, Canaan Bright Sight Co., Ltd
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */
#include <asm/io.h>
#include <common.h>
#include <errno.h>
#include <linux/delay.h>
#include <stdio.h>

#include "k230_wdt.h"

#define K230_SYSCTL_CLKEN_CFG   0x91100050UL
#define K230_SYSCTL_CLKDIV_CFG  0x91100058UL
#define K230_RMU_PERI_RST_REG   0x91101020UL

#define K230_WDT0_BASE          0x91106000UL
#define K230_WDT1_BASE          0x91106800UL

#define K230_WDT_REG_CR         0x00U
#define K230_WDT_REG_TORR       0x04U
#define K230_WDT_REG_CRR        0x0CU

#define K230_WDT_CR_EN          (1U << 0)
#define K230_WDT_CR_RMOD        (1U << 1)
#define K230_WDT_CRR_RESTART    0x76U

#define K230_WDT_OSC_HZ         24000000ULL
#define K230_WDT_CLK_DIV        64ULL
#define K230_WDT_DEFAULT_SEC    30U

struct k230_wdt_hw_desc {
	unsigned long base;
	uint32_t pclk_bit;
	uint32_t clk_bit;
	uint32_t div_shift;
	uint32_t rst_bit;
	uint32_t apb_rst_bit;
};

static const struct k230_wdt_hw_desc g_wdt_descs[2] = {
	[K230_WDT0] = {
		.base        = K230_WDT0_BASE,
		.pclk_bit    = 1U,
		.clk_bit     = 5U,
		.div_shift   = 3U,
		.rst_bit     = 12U,
		.apb_rst_bit = 14U,
	},
	[K230_WDT1] = {
		.base        = K230_WDT1_BASE,
		.pclk_bit    = 2U,
		.clk_bit     = 6U,
		.div_shift   = 9U,
		.rst_bit     = 13U,
		.apb_rst_bit = 15U,
	},
};

static const struct k230_wdt_hw_desc *k230_wdt_desc(unsigned int id)
{
	if (id >= 2U)
		return NULL;
	return &g_wdt_descs[id];
}

static void k230_wdt_enable_clock(const struct k230_wdt_hw_desc *d)
{
	uint32_t clken, clkdiv;

	clken = readl((void *)K230_SYSCTL_CLKEN_CFG);
	clken |= (1U << d->pclk_bit) | (1U << d->clk_bit);
	writel(clken, (void *)K230_SYSCTL_CLKEN_CFG);

	clkdiv = readl((void *)K230_SYSCTL_CLKDIV_CFG);
	clkdiv &= ~(0x3FU << d->div_shift);
	clkdiv |= ((uint32_t)(K230_WDT_CLK_DIV - 1ULL) << d->div_shift) | (1U << 31);
	writel(clkdiv, (void *)K230_SYSCTL_CLKDIV_CFG);
}

int k230_wdt_arm(unsigned int id, uint16_t timeout_sec)
{
	const struct k230_wdt_hw_desc *d = k230_wdt_desc(id);
	uint32_t ctrl, top;
	uint64_t target_cycles;
	uint64_t wdt_hz = K230_WDT_OSC_HZ / K230_WDT_CLK_DIV;

	if (!d)
		return -EINVAL;

	if (timeout_sec == 0)
		timeout_sec = K230_WDT_DEFAULT_SEC;

	k230_wdt_enable_clock(d);

	target_cycles = (uint64_t)timeout_sec * wdt_hz;
	for (top = 0; top < 15U; top++) {
		if ((1ULL << (16U + top)) >= target_cycles)
			break;
	}

	/* Reset-only mode (RMOD = 0), program TOP/TOP_INIT, restart and enable */
	ctrl = readl((void *)(d->base + K230_WDT_REG_CR));
	ctrl &= ~K230_WDT_CR_RMOD;
	writel(ctrl, (void *)(d->base + K230_WDT_REG_CR));
	writel(top | (top << 4), (void *)(d->base + K230_WDT_REG_TORR));
	writel(K230_WDT_CRR_RESTART, (void *)(d->base + K230_WDT_REG_CRR));
	writel(ctrl | K230_WDT_CR_EN, (void *)(d->base + K230_WDT_REG_CR));
	writel(K230_WDT_CRR_RESTART, (void *)(d->base + K230_WDT_REG_CRR));

	printf("K230 wdt%u: armed (req=%us, top=%u)\n", id, timeout_sec, top);
	return 0;
}

void k230_wdt_feed(unsigned int id)
{
	const struct k230_wdt_hw_desc *d = k230_wdt_desc(id);

	if (!d)
		return;
	writel(K230_WDT_CRR_RESTART, (void *)(d->base + K230_WDT_REG_CRR));
}

void k230_wdt_stop(unsigned int id)
{
	const struct k230_wdt_hw_desc *d = k230_wdt_desc(id);
	uint32_t rst_mask, val;

	if (!d)
		return;

	rst_mask = (1U << d->rst_bit) | (1U << d->apb_rst_bit);
	val = readl((void *)K230_RMU_PERI_RST_REG);
	/* Active-low reset pulse (RW_0) */
	writel(val & ~rst_mask, (void *)K230_RMU_PERI_RST_REG);
	udelay(10);
	writel(val | rst_mask, (void *)K230_RMU_PERI_RST_REG);
}

bool k230_wdt_is_enabled(unsigned int id)
{
	const struct k230_wdt_hw_desc *d = k230_wdt_desc(id);

	if (!d)
		return false;
	return (readl((void *)(d->base + K230_WDT_REG_CR)) & K230_WDT_CR_EN) != 0;
}
