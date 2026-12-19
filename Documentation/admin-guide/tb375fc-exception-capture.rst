TB375FC exception capture
=========================

Purpose
-------

TB375FC bring-up can produce more than one failure before Android recovers:
the experimental 6.18 boot can reset first, and the first stock 6.1 boot can
then fail before a later stock boot succeeds. Treat every reset as a separate
event. A single ``expdb has data`` bit is not enough to describe or preserve
that sequence.

Kernel capture path
-------------------

The diagnostic 6.18 kernel must keep the normal exception path intact:

* arm64 ``die()`` prints the oops and reaches ``oops_exit()``;
* ``oops_exit()`` calls ``kmsg_dump(KMSG_DUMP_OOPS)``;
* when ``oops=panic`` is selected, ``panic()`` continues through ``vpanic()``
  and the standard panic dumper;
* ramoops console records printk output continuously, including the kernel
  banner, exception details, register dump, stack trace, and module list.

Do not add a second ad-hoc write to ``dprzs[0]``. Such a write competes with
the pstore dumper and can erase the standard record. Do not park the faulting
CPU before ``__die()``, ``oops_exit()``, or ``vpanic()``.

Diagnostic builds can enable ``CONFIG_TB375FC_PSTORE_APPEND``. At ramoops
registration it scans the dmesg persistent-RAM zones and selects the first
empty zone. Before each standard oops or panic dump, it scans again from the
next slot so holes left by previously exported records cannot make it overwrite
a later occupied slot. If all zones are occupied, the write returns
``-ENOSPC`` and preserves the existing records. The kernel logs the effective
physical range, record size, number and address of dmesg slots, console,
ftrace and pmsg sizes, ECC setting, and next slot.

This is a bounded journal, not an unlimited store. A single oops followed by
``oops=panic`` may consume separate Oops and Panic records. Export records
before the slots fill. Removing a pstore file erases that individual RAM
record; do so only after the host has archived and verified it.

Layout and integrity
--------------------

The current 6.18 diagnostic command line uses ``mem_address=0x48090000``,
``mem_size=0xe0000``, ``record_size=0x20000``, ``console_size=0x40000``,
``pmsg_size=0``, and ``ftrace_size=0``. This gives five dmesg slots for that
layout. The registration log is authoritative for the effective layout; do
not infer it solely from a command line or a config fragment.

The previously captured stock 6.1 command line included
``ramoops.pmsg_size=0x80000``. Its effective record size, ftrace area, DT
configuration, and probe result still need to be measured. Therefore the
6.18 slot map cannot be assumed to match the stock 6.1 slot map. The append
option only prevents overwrites when the next kernel uses a compatible
physical layout.

Ramoops' persistent-RAM signature/ECC and the MediaTek LK ``KEDUMP_CRC`` are
different integrity checks. This kernel change does not update LK's CRC or
repair ``kedump: temp pstore crc fail``. Archive each raw dump on the host and
verify its byte length and SHA256; keep the LK/AEE CRC and section metadata in
the event manifest as well.

Required LK/AEE handoff
-----------------------

The 6.18 kernel source does not contain the MediaTek LK/AEE implementation
that emits ``kedump: skip due to expdb has data``. Full retention across the
6.18-to-stock transition requires an early-boot handoff outside this kernel
tree:

1. Before starting the next kernel, LK must snapshot the previous ramoops
   bytes to an independent event record, including event sequence, reset
   reason, length, and CRC. It must preserve prior records and report a failed
   CRC without treating stale bytes as a valid event.
2. If stock 6.1 then crashes, LK/AEE must save that as another event even when
   the earlier 6.18 event is already present. A populated expdb must not cause
   the new event to be skipped.
3. After stock Android recovers, the host collects all event records, the full
   expdb partition, pstore files, current partition hashes, and the exact
   tested image manifest. It must verify the device-side and host-side lengths
   and hashes before any record is cleared.

The MediaTek LK/AEE sources are not present in this 6.18 kernel source tree, so
this kernel change cannot by itself guarantee preservation of the subsequent
stock 6.1 crash. Do not report the complete two-event flow as validated until
that handoff is implemented and its CRC/append behavior is verified.

Watchdog capture
----------------

The MediaTek WDT driver logs a clear marker in its pretimeout IRQ before
notifying the watchdog core. That marker is captured only if the platform
provides the bark IRQ and pretimeout is active. Continuous ramoops console
logging retains the printk tail during a hang. A hard watchdog reset that
prevents Linux from running its IRQ handler still requires the platform
watchdog/firmware path to preserve the final registers and reset reason.
