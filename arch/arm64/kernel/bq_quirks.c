// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung beyond1q early quirks.
 *
 * The bootloader leaves the APSS watchdog running.  Stop it before the
 * watchdog driver (or a missing userspace watchdog daemon) can reset the
 * board.  The machine check is mandatory: QEMU virt must never touch
 * 0x17c10000, or it takes an external abort before userspace starts.
 *
 * The gadget guard exists because the bring-up kernel has no shell: when
 * the configfs gadget never reaches dwc3_gadget_run_stop(), the board just
 * sits until the bootloader gives up and boots Android, and the pstore
 * console region has already been scrambled by then.  A hard panic three
 * seconds after late init hands the full dmesg to pstore instead, which is
 * the only reliable record on this board.  QEMU virt must skip it too.
 */

#include <linux/init.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/printk.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/panic.h>

#define BQ_APSS_WDT_BASE	0x17c10000
#define BQ_APSS_WDT_CTL		0x08

/* Set by dwc3_gadget_run_stop() once the pullup has really taken. */
bool bq_gadget_ok;

static struct hrtimer bq_gadget_guard;

static enum hrtimer_restart bq_gadget_guard_fn(struct hrtimer *timer)
{
	if (!bq_gadget_ok)
		panic("BQ_GADGET_STUCK");
	return HRTIMER_NORESTART;
}

static int __init beyond1q_arm_gadget_guard(void)
{
	if (!of_machine_is_compatible("samsung,beyond1q"))
		return 0;

	hrtimer_setup(&bq_gadget_guard, bq_gadget_guard_fn, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL);
	hrtimer_start(&bq_gadget_guard, ktime_set(30, 0), HRTIMER_MODE_REL);
	pr_info("bq: gadget guard armed for +30s\n");
	return 0;
}
late_initcall(beyond1q_arm_gadget_guard);

static int __init beyond1q_stop_apss_wdt(void)
{
	void __iomem *base;

	if (!of_machine_is_compatible("samsung,beyond1q"))
		return 0;

	base = ioremap(BQ_APSS_WDT_BASE, 0x1000);
	if (!base)
		return -ENOMEM;

	writel(0, base + BQ_APSS_WDT_CTL);
	iounmap(base);

	pr_info("bq: APSS watchdog stopped at 0x%08x\n", BQ_APSS_WDT_BASE);
	return 0;
}
early_initcall(beyond1q_stop_apss_wdt);
