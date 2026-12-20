// SPDX-License-Identifier: GPL-2.0-only
/*
 * Disposable four-CPU ACK test. A and B share a CPU. A runs with B
 * runnable before blocking. B chooses one action and then sleeps into
 * a real stopper. No test writes to scheduler state or calls a picker.
 * Only count an action if A's own path marker matches at stopper entry.
 */
static struct cpu_stop_work trial_work;
static DECLARE_COMPLETION(trial_done);
static struct task_struct *trial_a;
static unsigned int trial_src, trial_dst;
static int trial_mode;

static bool trial_clean(struct rq *rq, struct task_struct *p, bool active)
{
	struct eevdf_entity *s = eevdf_state(&p->se);

	return !task_delayed(p) && hlist_unhashed(&s->delayed_node) &&
		!s->delayed_task && !!p->se.on_rq == active &&
		!!task_on_rq_queued(p) == active &&
		!!list_empty(&p->se.group_node) != active &&
		s->observer_cpu == (active ? (int)cpu_of(rq) + 1 : -1);
}

static int trial_stop(void *arg)
{
	struct rq *rq = this_rq();
	struct task_struct *b = arg;
	struct rq_flags rf;
	bool early = trial_mode == 1;
	int path;

	/* A and B cannot exit or resume before this callback. */
	rq_lock_irqsave(rq, &rf);
	path = eevdf_state(&trial_a->se)->trial_path;
	atomic_inc(&probe_callbacks);
	if (rq->stop != current || rq->curr != current ||
	    cpu_of(rq) != trial_src || !trial_clean(rq, b, false) ||
	    !trial_clean(rq, trial_a, early) ||
	    rq->cfs.h_nr_running != eevdf_rq(&rq->cfs)->h_nr_runnable) {
		atomic_inc(&probe_errors);
	} else if (early && path == 1) {
		atomic_inc(&probe_early);
	} else if (trial_mode == 2 && path == 2) {
		atomic_inc(&probe_move);
	} else if (trial_mode >= 3 && path == 3) {
		atomic_inc(&probe_stop);
		if (eevdf_state(&b->se)->trial_path == 3)
			atomic_inc(&probe_double);
		if (rq->nr_running == 1 && !rq->cfs.h_nr_running &&
		    list_empty(&rq->cfs_tasks))
			atomic_inc(&probe_alone);
	}
	rq_unlock_irqrestore(rq, &rf);
	wake_up_process(b);
	return 0;
}

static int trial_peer(void *arg)
{
	struct task_struct *a = arg;

	if (trial_mode == 2 && set_cpus_allowed_ptr(a, cpumask_of(trial_dst)))
		atomic_inc(&probe_errors);
	preempt_disable();
	eevdf_state(&current->se)->trial_path = 0;
	if (trial_mode == 1 && !wake_up_process(a))
		atomic_inc(&probe_errors);
	/* In the fourth case give B time to go ahead of sleeping A. */
	if (trial_mode == 4)
		udelay(1800);
	if (stop_one_cpu_nowait(smp_processor_id(), trial_stop, current, &trial_work)) {
		set_current_state(TASK_UNINTERRUPTIBLE);
		schedule_preempt_disabled();
		__set_current_state(TASK_RUNNING);
	} else {
		atomic_inc(&probe_errors);
	}
	preempt_enable();
	if (trial_mode != 1 && !wake_up_process(a))
		atomic_inc(&probe_errors);
	complete(&trial_done);
	return 0;
}

static int trial_main(void *unused)
{
	int i;

	trial_a = current;
	for (i = 0; i < 96; i++) {
		struct task_struct *b;
		unsigned int expected;

		if (set_cpus_allowed_ptr(current, cpumask_of(trial_src))) {
			atomic_inc(&probe_errors);
			break;
		}
		trial_mode = i % 4 + 1;
		expected = trial_mode == 2 ? trial_dst : trial_src;
		reinit_completion(&trial_done);
		b = kthread_create_on_cpu(trial_peer, current, trial_src, "ee-peer/%u");
		if (IS_ERR(b)) {
			atomic_inc(&probe_errors);
			break;
		}
		atomic_inc(&probe_attempts);
		preempt_disable();
		eevdf_state(&current->se)->trial_path = 0;
		wake_up_process(b);
		udelay(600 + (i % 3) * 400);
		set_current_state(TASK_UNINTERRUPTIBLE);
		schedule_preempt_disabled();
		__set_current_state(TASK_RUNNING);
		if (smp_processor_id() != expected)
			atomic_inc(&probe_errors);
		else if (trial_mode == 2)
			atomic_inc(&probe_dest);
		preempt_enable();
		wait_for_completion(&trial_done);
		if (atomic_read(&probe_errors))
			break;
		msleep(5);
	}
	atomic_set(&probe_done, 1);
	return 0;
}

static int __init trial_init(void)
{
	struct task_struct *a;

	trial_src = cpumask_last(cpu_online_mask);
	trial_dst = cpumask_first(cpu_online_mask);
	a = kthread_run(trial_main, NULL, "ee-owner");
	if (IS_ERR(a)) {
		atomic_inc(&probe_errors);
		atomic_set(&probe_done, 1);
	}
	return 0;
}
late_initcall(trial_init);
