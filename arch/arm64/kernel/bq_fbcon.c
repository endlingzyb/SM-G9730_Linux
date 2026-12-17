// SPDX-License-Identifier: GPL-2.0
/*
 * beyond1q: render printk output straight into the framebuffer the bootloader
 * left scanning, without DRM / fbcon / a shadow buffer.
 *
 * The LK bootloader programs the DPU+DSI to continuously scan physical
 * 0x9c400000 as 1440x3040, 32bpp.  simpledrm renders into a shmem buffer and
 * only blits damage areas, so its console text never reaches the panel.
 * This console owns that memory directly.
 */
#include <linux/console.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/string.h>

#include "bq_font16x32.h"

#define BQCON_PHYS	0x9c400000UL
#define BQCON_W		1440
#define BQCON_H		3040
#define BQCON_COLS	(BQCON_W / BQ_FONT_W)	/* 90  */
#define BQCON_ROWS	(BQCON_H / BQ_FONT_H)	/* 95  */

#define BQCON_FG	0x00ffffffu
#define BQCON_BG	0x00000000u

static u32 *bqcon_fb;
static unsigned int bqcon_x, bqcon_y;

static void bqcon_fill_run(unsigned int row, u32 val)
{
	u32 *p = bqcon_fb + (size_t)row * BQCON_W;
	int i;

	for (i = 0; i < BQCON_W; i++)
		p[i] = val;
}

static void bqcon_clear(void)
{
	unsigned int row;

	for (row = 0; row < BQCON_H; row++)
		bqcon_fill_run(row, BQCON_BG);
	dsb(sy);
	bqcon_x = 0;
	bqcon_y = 0;
}

static void bqcon_move_up(void)
{
	/* no cheap scroll on a WC mapping: start a fresh page instead */
	bqcon_clear();
}

static void bqcon_glyph(unsigned int cx, unsigned int cy, unsigned char ch)
{
	const unsigned char *g;
	unsigned int r, b;
	u32 *row;

	if (ch < BQ_FONT_FIRST || ch > BQ_FONT_LAST)
		ch = '?';
	g = bq_font16x32 + (size_t)(ch - BQ_FONT_FIRST) * 64;

	for (r = 0; r < BQ_FONT_H; r++) {
		u8 hi = g[r * 2], lo = g[r * 2 + 1];

		row = bqcon_fb + (size_t)(cy * BQ_FONT_H + r) * BQCON_W +
		      cx * BQ_FONT_W;
		for (b = 0; b < 8; b++)
			row[b] = (hi & (0x80 >> b)) ? BQCON_FG : BQCON_BG;
		for (b = 0; b < 8; b++)
			row[8 + b] = (lo & (0x80 >> b)) ? BQCON_FG : BQCON_BG;
	}
}

static void bqcon_putc(unsigned char c)
{
	switch (c) {
	case '\n':
		bqcon_x = 0;
		bqcon_y++;
		break;
	case '\r':
		bqcon_x = 0;
		break;
	case '\b':
		if (bqcon_x)
			bqcon_x--;
		bqcon_glyph(bqcon_x, bqcon_y, ' ');
		break;
	case '\t':
		bqcon_x = (bqcon_x + 8) & ~7u;
		break;
	default:
		if (c < 0x20)
			return;
		bqcon_glyph(bqcon_x, bqcon_y, c);
		bqcon_x++;
		break;
	}

	if (bqcon_x >= BQCON_COLS) {
		bqcon_x = 0;
		bqcon_y++;
	}
	if (bqcon_y >= BQCON_ROWS)
		bqcon_move_up();
}

static void bqcon_write(struct console *co, const char *s, unsigned int count)
{
	unsigned int i;

	if (!bqcon_fb)
		return;
	for (i = 0; i < count; i++)
		bqcon_putc((unsigned char)s[i]);
	dsb(sy);
}

static struct console bqcon = {
	.name	= "bqcon",
	.write	= bqcon_write,
	.flags	= CON_PRINTBUFFER | CON_ENABLED,	/* fix3z21: 否则 register_console 会丢弃它 */
	.index	= -1,
};


static int __init bqcon_init(void)
{
	bqcon_fb = ioremap_wc(BQCON_PHYS, (size_t)BQCON_W * BQCON_H * 4);
	if (!bqcon_fb) {
		pr_err("bqcon: ioremap_wc(%lx) failed\n", (unsigned long)BQCON_PHYS);
		return -ENOMEM;
	}
	bqcon_clear();
	register_console(&bqcon);
	pr_info("bqcon: console on %lx %ux%u %ux%u chars\n",
		(unsigned long)BQCON_PHYS, BQCON_W, BQCON_H, BQCON_COLS, BQCON_ROWS);
	return 0;
}
console_initcall(bqcon_init);