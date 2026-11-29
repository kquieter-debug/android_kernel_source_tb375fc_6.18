/* SPDX-License-Identifier: GPL-2.0-only */
#include <linux/linkage.h>

/* Stage A watchdog marker. Keep SP and the current EL1 translation active. */
SYM_FUNC_START(tb375fc_pid1_latch)
	msr	daifset, #0xf
	movz	x30, #0x09ee
	movk	x30, #0x257a, lsl #16
	movk	x30, #0x2ac4, lsl #32
	dsb	sy
	.globl	tb375fc_pid1_stop
	.type	tb375fc_pid1_stop, %notype
tb375fc_pid1_stop:
	b	tb375fc_pid1_stop
SYM_FUNC_END(tb375fc_pid1_latch)
