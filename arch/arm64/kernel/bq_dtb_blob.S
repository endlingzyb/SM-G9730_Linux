/* SPDX-License-Identifier: GPL-2.0 */
/*
 * fix3z31: must NOT live in .init.data.  The unflattened device tree keeps
 * property name/value pointers straight into this blob (drivers/of/fdt.c:
 * pp->name = pname; pp->value = val), so freeing initmem turns every
 * runtime DT property read into garbage (seen as 0xCC in
 * /sys/firmware/devicetree, empty OF modalias, module probe ENODEV).
 */
	.section .data, "aw"
	.balign 8
	.global __bq_dtb_start
__bq_dtb_start:
	.incbin "arch/arm64/boot/dts/qcom/sm8150-samsung-beyond1q.dtb"
	.global __bq_dtb_end
__bq_dtb_end:
