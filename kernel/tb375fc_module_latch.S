/* SPDX-License-Identifier: GPL-2.0-only */
#include <linux/linkage.h>

/* Separate endpoints; x19 retains the signed detail for local VM inspection. */
.macro tb375fc_b_marker name, low, high, top
	msr	daifset, #0xf
	movz	x30, #\low
	movk	x30, #\high, lsl #16
	movk	x30, #\top, lsl #32
	dsb	sy
	.globl	\name
\name:
	b	\name
.endm

SYM_FUNC_START(tb375fc_module_latch)
	mov	x19, x1
	cbz	x0, .Lsuccess
	cmp	x0, #1
	b.eq	.Lload_fail
	tb375fc_b_marker tb375fc_module_query_fail_stop, 0x5631, 0xd694, 0x593a
.Lload_fail:
	tb375fc_b_marker tb375fc_module_load_fail_stop, 0x31f2, 0xce40, 0x4b13
.Lsuccess:
	tb375fc_b_marker tb375fc_module_live_stop, 0xa973, 0xb267, 0x51c8
SYM_FUNC_END(tb375fc_module_latch)
