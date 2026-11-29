/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_TB375FC_DIAG_H
#define _LINUX_TB375FC_DIAG_H

#include <linux/init.h>

#ifdef CONFIG_TB375FC_DIAG_PID1_LATCH
int __init tb375fc_diag_pin_pid1(const char *init_path);
#endif

#ifdef CONFIG_TB375FC_DIAG_MODULE_LATCH
#define TB375FC_DIAG_MODULE_RESULT 0x54423342
int __init tb375fc_diag_pin_module(const char *init_path);
long tb375fc_diag_module_result(unsigned long stage, unsigned long value);
#endif

#ifdef CONFIG_TB375FC_DIAG_FIRST_USB_LATCH
int __init tb375fc_diag_pin_first_usb(const char *init_path);
#endif

#ifdef CONFIG_TB375FC_DIAG_VENDOR_LATCH
#define TB375FC_DIAG_VENDOR_INIT "/tb375fc-diag-vendor-init"
#define TB375FC_DIAG_VENDOR_RESULT 0x54423343
int __init tb375fc_diag_pin_vendor(void);
long tb375fc_diag_vendor_result(unsigned long stage, long detail);
#endif

#endif
