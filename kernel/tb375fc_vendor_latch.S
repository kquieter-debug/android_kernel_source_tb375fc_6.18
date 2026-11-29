/* SPDX-License-Identifier: GPL-2.0-only */
#include <linux/linkage.h>

/* Each outcome has its own stopped PC and nonce in x30. */
.macro tb375fc_c_marker name, low, high, top
	msr	daifset, #0xf
	movz	x30, #\low
	movk	x30, #\high, lsl #16
	movk	x30, #\top, lsl #32
	dsb	sy
	.globl	\name
\name:
	b	\name
.endm

SYM_FUNC_START(tb375fc_vendor_latch)
	mov	x19, x1		// preserve signed detail without narrowing
	cbz	x0, .Llive
	cmp	x0, #1
	b.eq	.Lload_fail
	cmp	x0, #2
	b.eq	.Lassert_fail
	/* The C gate validates stage 3 before calling here. */
	tb375fc_c_marker tb375fc_vendor_baseline_fail_stop, 0xb194, 0x5f8c, 0x43c4
.Lassert_fail:
	tb375fc_c_marker tb375fc_vendor_assert_fail_stop, 0xa72f, 0xe460, 0x43c3
.Lload_fail:
	tb375fc_c_marker tb375fc_vendor_load_fail_stop, 0x6381, 0x9bd5, 0x43c2
.Llive:
	tb375fc_c_marker tb375fc_vendor_live_stop, 0xe6d2, 0x7af0, 0x43c1
SYM_FUNC_END(tb375fc_vendor_latch)
