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
CPU before ``__die()``, ``oops_exit()``, or ``vpanic()``. The one exception is
the stock-readable log tail described below, which writes two fixed 4 KiB
ranges of ``dprzs[0]`` and runs after the pstore dumper.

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

Recovery pre-probe snapshot
---------------------------

With ``tb375fc.ramoops_evidence_only=1``, the early ramoops path copies the
exact ``0x48090000/0xe0000`` reserved range to a read-only kernel buffer before
ramoops probe can normalize it. Auto mode, selected with
``tb375fc.ramoops_evidence_only=auto``, does this only when the saved kernel
command line contains ``androidboot.mode=fastboot``, ``fastbootd``, or
``recovery`` (the same values are also accepted with ``androidboot.bootmode``).
When selected, it skips both early and late ramoops registration. Normal boot
continues through regular ramoops registration and kmsg-tail operation.

The board LK must be verified to pass those mode values to Linux before using
auto mode for a recovery handoff. If no supported token is present, auto mode
logs that it was not selected and standard ramoops registration continues.
The read-only 917,504-byte snapshot is exported as
``/sys/kernel/tb375fc_ramoops_raw``; a privileged recovery collector should
save it before another reboot. QEMU verification does not prove LK mode-token
propagation or board retention.

Stock-readable log tail
-----------------------

``CONFIG_TB375FC_KMSG_TAIL`` keeps a copy of the kernel log tail that the
stock 6.1 kernel can read. The stock kernel splits the persistent RAM into
31 dmesg zones of 4 KiB and rejects larger ones, so after a rollback neither
the 0x20000-byte dmesg records nor the console zone of this kernel is
visible, whether the previous boot ended in an oops or in a hang.

Two stock slots lie inside the first dmesg zone of this kernel. They are
rewritten through that zone's existing mapping with the stock buffer header
(``sig`` ``0x43474244``, ``start`` 0, ``size``), so no zone or allocation is
added:

=========  ========  ===========================================================
Stock slot  Offset    Content
=========  ========  ===========================================================
30         0x1e000   Newest log text, at most 3892 bytes, cut at line
                     boundaries. Refreshed once per second and at oops or
                     panic.
29         0x1d000   The log text immediately before slot 30, or, once an
                     oops or panic has been dumped, the first bytes of that
                     crash, from its ``Internal error``, ``Oops``, ``cut
                     here``, or ``Kernel panic`` line.
=========  ========  ===========================================================

Each record starts with a standard ramoops header line
(``====<seconds>.<microseconds>-<D|O|P>\n``), which the stock reader strips,
followed by one marker line ``TB375FC-KMSG-TAIL <release> write=<n>
reason=<REFRESH|Oops|Panic> seq=<first>-<last>``, then the log text. The two
records of one update share the same ``write`` number; after a watchdog reset
they may come from consecutive updates, in which case their text overlaps.

The option requires a first dmesg zone of at least 0x1f000 bytes and ECC
disabled. Otherwise it logs why it is disabled and does nothing.

Refresh runs from a pinned, interrupt-safe timer on every CPU, so the slots
stay fresh as long as any CPU still takes timer interrupts. One update per
period is made, whichever CPU fires first, and a refresh never replaces a
dumped crash head. No update ever waits on another one: the lock is retried
for a bounded number of tries and the update is then dropped, because the
holder may be a refresh on a CPU that ``panic()`` has already stopped.

The refresh costs one log read per second in interrupt context, on the order
of the time needed to walk the printk ring buffer. Keep the option enabled
only while diagnosing boot failures.

A standard dmesg record longer than 0x1d000 bytes covers these two ranges.
That needs an incompressible log, because records are deflate-compressed by
default; a compressed one stops well before the slots. The stock-readable
dumper is registered after the pstore dumper and runs after it, so the two
records are restored, but the corresponding part of the standard
``dmesg-ramoops-0`` record is lost. On the stock kernel the records
appear as ``/sys/fs/pstore/dmesg-ramoops-30`` and ``dmesg-ramoops-29``.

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
