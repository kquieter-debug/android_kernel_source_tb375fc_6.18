/* SPDX-License-Identifier: GPL-2.0 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM module

#define TRACE_INCLUDE_PATH trace/hooks
#if !defined(_TRACE_HOOK_MODULE_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_HOOK_MODULE_H
#include <trace/hooks/vendor_hooks.h>
/*
 * Following tracepoints are not exported in tracefs and provide a
 * mechanism for vendor modules to hook and extend functionality
 */
struct module;
/*
 * The allocation remains mapped and owned by the module allocator here.
 * A security owner may clear allow to quarantine it instead of returning it
 * to execmem. The event deliberately has no module pointer: successful init
 * allocations are released asynchronously after their metadata is detached.
 */
DECLARE_RESTRICTED_HOOK(android_rvh_module_memory_release,
		TP_PROTO(void *base, unsigned int size, bool *allow),
		TP_ARGS(base, size, allow), 1);

DECLARE_HOOK(android_vh_free_mod_mem,
		TP_PROTO(const struct module *mod),
		TP_ARGS(mod));

DECLARE_HOOK(android_vh_set_mod_perm_after_init,
		TP_PROTO(const struct module *mod),
		TP_ARGS(mod));

DECLARE_HOOK(android_vh_set_mod_perm_before_init,
		TP_PROTO(const struct module *mod),
		TP_ARGS(mod));

#endif /* _TRACE_HOOK_MODULE_H */
/* This part must be outside protection */
#include <trace/define_trace.h>
