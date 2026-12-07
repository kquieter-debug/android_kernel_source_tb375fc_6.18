/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_LENOVO_SCHED_H
#define _LINUX_LENOVO_SCHED_H

#include <linux/types.h>
#include <uapi/linux/sched/types.h>

struct task_struct;

enum lenovo_sched_origin {
	LENOVO_SCHED_OTHER_SETATTR = 0,
	LENOVO_SCHED_OTHER_NICE = 1,
	LENOVO_SCHED_WORKER = 2,
};

enum lenovo_sched_phase {
	LENOVO_SCHED_PREPARE = 0,
	LENOVO_SCHED_FINISH = 1,
};

struct lenovo_sched_token {
	u64 generation;
	u64 external_epoch;
};

/*
 * Scheduler-private coordination, not a userspace ABI. The hook runs with the
 * target task's pi_lock and rq lock held and interrupts disabled. Callbacks
 * must not sleep, acquire another pi/rq lock or retain this stack transaction.
 *
 * PREPARE exists only for WORKER: before is the locked normal-parameter
 * snapshot; after is a normalized request projection, not an applied result.
 * The error starts at -ENODEV; a live owner must explicitly authorize with 0.
 * Each PREPARE, including rejection, has exactly one locked FINISH. Validation
 * errors before PREPARE have no transaction and are returned to the worker.
 * FINISH has prepare_error == NULL, result is the setter result and after is
 * a fresh locked snapshot. OTHER origins emit FINISH on success only, including
 * same-value reassertions. Their token is zero and they never emit PREPARE.
 *
 * Snapshots describe normal parameters, never PI-effective priority. Only
 * RESET_ON_FORK is represented in sched_flags. sched_nice always records the
 * static nice value; sched_priority is nonzero only for FIFO/RR. For fair
 * policies sched_runtime is the custom slice, or 0 for the default slice;
 * this preserves the setter's restore semantics. Deadline snapshots include
 * their runtime/deadline/period but are not admissible worker baselines.
 */
struct lenovo_sched_txn {
	enum lenovo_sched_origin origin;
	enum lenovo_sched_phase phase;
	struct lenovo_sched_token token;
	struct sched_attr before;
	struct sched_attr after;
	int result;
};

/*
 * Normal sleepable worker context, without lda/pi/rq locks held. The caller
 * owns a task reference. Only NORMAL/BATCH/FIFO/RR and RESET_ON_FORK are allowed;
 * no deadline, uclamp or scheduler-private flags. RESET_ON_FORK is accepted in
 * the input but always preserved from the locked current task, never changed
 * by a worker. A restoring owner must reject a baseline reset mismatch during
 * PREPARE. Always uses normal PI handling.
 */
int sched_setattr_lenovo_worker(struct task_struct *p,
		const struct sched_attr *attr,
		const struct lenovo_sched_token *token);

#endif /* _LINUX_LENOVO_SCHED_H */
