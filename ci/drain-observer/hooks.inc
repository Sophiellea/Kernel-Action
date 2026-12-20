// SPDX-License-Identifier: GPL-2.0-only
/*
 * Disposable ACK/QEMU probe, no vendor module. Two fair kthreads run on
 * the same CPU. A wakes B and consumes time while B waits, then blocks.
 * B queues its stopper and blocks too. Only count attempts in which the
 * scheduler itself delayed A and the only runnable task is the stopper.
 * No synthetic lag, queue counts, task flags, detach, migration or BUG().
 */
static struct task_struct *drain_obs_owner;
static struct task_struct *drain_obs_requester;
static struct cpu_stop_work drain_obs_work;
static unsigned int drain_obs_pending;

static bool drain_obs_only_delayed(struct rq *rq)
{
	return rq->cfs.h_nr_running &&
		rq->nr_running == 1 + rq->cfs.h_nr_running &&
		!eevdf_rq(&rq->cfs)->h_nr_runnable &&
		list_empty(&rq->cfs_tasks);
}

/* Before and after the actual fix, under the same rq lock. */
static void drain_obs_before_pick(struct rq *rq, struct task_struct *prev,
				  struct task_struct *next)
{
	if (prev != READ_ONCE(drain_obs_requester) || next != rq->stop)
		return;
	if (drain_obs_only_delayed(rq) && task_delayed(drain_obs_owner)) {
		drain_obs_pending = rq->cfs.h_nr_running;
		atomic_inc(&drain_obs_before);
		atomic_add(drain_obs_pending, &drain_obs_leaves);
	}
}

static void drain_obs_after_pick(struct rq *rq, struct task_struct *prev,
				 struct task_struct *next)
{
	if (prev != READ_ONCE(drain_obs_requester) || next != rq->stop ||
	    !drain_obs_pending)
		return;
	if (rq->nr_running == 1 && !rq->cfs.h_nr_running &&
	    !task_delayed(drain_obs_owner) && !task_on_rq_queued(drain_obs_owner))
		atomic_add(drain_obs_pending, &drain_obs_cleaned);
	else if (DRAIN_OBS_FIXED)
		atomic_inc(&drain_obs_errors);
}

static int drain_obs_stop(void *arg)
{
	struct rq *rq = this_rq();
	struct rq_flags rf;

	rq_lock_irqsave(rq, &rf);
	if (!drain_obs_pending || current != rq->stop || current != rq->curr)
		goto out;
	if (rq->nr_running == 1 && !rq->cfs.h_nr_running) {
		atomic_inc(&drain_obs_alone);
		goto out;
	}
#if !DRAIN_OBS_FIXED
	if (drain_obs_only_delayed(rq) && rq->cfs.h_nr_running == drain_obs_pending) {
		struct task_struct *stop = rq->stop;
		struct task_struct *chosen;

		update_rq_clock(rq);
		/* Reproduce the selection only. Never detach the returned task. */
		rq->stop = NULL;
		chosen = pick_migrate_task(rq);
		rq->stop = stop;
		atomic_inc(&drain_obs_picks);
		if (chosen == rq->idle && rq->nr_running == 1 &&
		    !rq->cfs.h_nr_running && !task_delayed(drain_obs_owner))
			atomic_inc(&drain_obs_idle);
		else
			atomic_inc(&drain_obs_errors);
	}
#endif
out:
	rq_unlock_irqrestore(rq, &rf);
	wake_up_process(arg);
	return 0;
}

static int drain_obs_peer(void *arg)
{
	preempt_disable();
	drain_obs_pending = 0;
	WRITE_ONCE(drain_obs_requester, current);
	if (stop_one_cpu_nowait(smp_processor_id(), drain_obs_stop, current,
				&drain_obs_work)) {
		set_current_state(TASK_UNINTERRUPTIBLE);
		schedule_preempt_disabled();
		__set_current_state(TASK_RUNNING);
	} else {
		atomic_inc(&drain_obs_errors);
	}
	WRITE_ONCE(drain_obs_requester, NULL);
	preempt_enable();
	wake_up_process(arg);
	return 0;
}

static int drain_obs_main(void *arg)
{
	unsigned int cpu = (unsigned long)arg;
	int i;

	drain_obs_owner = current;
	for (i = 0; i < 64; i++) {
		struct task_struct *b;

		b = kthread_create_on_cpu(drain_obs_peer, current, cpu, "drain-peer/%u");
		if (IS_ERR(b)) {
			atomic_inc(&drain_obs_errors);
			break;
		}
		atomic_inc(&drain_obs_attempts);
		/* Both peers are pinned locally. Sleep before the other can run. */
		preempt_disable();
		wake_up_process(b);
		udelay(600 + (i % 3) * 400);
		set_current_state(TASK_UNINTERRUPTIBLE);
		schedule_preempt_disabled();
		__set_current_state(TASK_RUNNING);
		preempt_enable();
		if (atomic_read(&drain_obs_errors) || atomic_read(&drain_obs_idle) ||
		    atomic_read(&drain_obs_alone))
			break;
		msleep(10);
	}
	atomic_set(&drain_obs_done, 1);
	return 0;
}

static int __init drain_obs_init(void)
{
	unsigned int cpu = cpumask_last(cpu_online_mask);
	struct task_struct *a;

	a = kthread_create_on_cpu(drain_obs_main, (void *)(unsigned long)cpu,
				  cpu, "drain-main/%u");
	if (IS_ERR(a)) {
		atomic_inc(&drain_obs_errors);
		atomic_set(&drain_obs_done, 1);
	} else {
		wake_up_process(a);
	}
	return 0;
}
late_initcall(drain_obs_init);
