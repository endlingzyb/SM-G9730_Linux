// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung beyond1q: replace the bootloader-provided live FDT with the
 * built-in DTB before memblock and reserved-memory are initialized.
 *
 */

#include <linux/init.h>
#include <linux/of_fdt.h>
#include <linux/printk.h>

#include <asm/memory.h>
#include <asm/mmu.h>
#include <asm/setup.h>

extern char __bq_dtb_start[];

void __init bq_dtb_swap_live_tree(void)
{
	unsigned long root = of_get_flat_dt_root();

	/*
	 * QEMU virt has neither compatible string.  Do not touch its FDT.
	 * The stock Samsung FDT is qcom,sm8150; after the swap the live tree
	 * is samsung,beyond1q, so a second call is a no-op.
	 */
	if (of_flat_dt_is_compatible(root, "samsung,beyond1q"))
		return;
	if (!of_flat_dt_is_compatible(root, "qcom,sm8150"))
		return;

	pr_info("bq: swapping live FDT to built-in DTB at %px\n",
		__bq_dtb_start);
	fixmap_unmap_fdt();
	setup_machine_fdt(__pa(__bq_dtb_start));
}
