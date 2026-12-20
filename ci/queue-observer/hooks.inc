
// SPDX-License-Identifier: GPL-2.0-only
/*
 * Test-only subscriber for ACK 6.1 queue transitions. No vendor code.
 * 0 = not seen, cpu+1 = enqueued there, -1 = dequeued.
 * Never change any scheduling decision or print while holding the rq lock.
 */
atomic_t observer_sleeps = ATOMIC_INIT(0);
atomic_t observer_mismatch = ATOMIC_INIT(0);
atomic_t observer_duplicate = ATOMIC_INIT(0);
atomic_t observer_wrong_cpu = ATOMIC_INIT(0);
atomic_t observer_visible = ATOMIC_INIT(0);
int observer_ready;

static void observer_add(void *unused, struct rq *rq, struct task_struct *p, int flags)
{
	struct eevdf_entity *s = eevdf_state(&p->se);

	if (!READ_ONCE(observer_ready) || !s)
		return;
	if (s->observer_cpu > 0)
		atomic_inc(&observer_duplicate);
	s->observer_cpu = cpu_of(rq) + 1;
}

static void observer_del(void *unused, struct rq *rq, struct task_struct *p, int flags)
{
	struct eevdf_entity *s = eevdf_state(&p->se);

	if (!READ_ONCE(observer_ready) || !s)
		return;
	if (s->observer_cpu == -1)
		atomic_inc(&observer_duplicate);
	if (s->observer_cpu > 0 && s->observer_cpu != cpu_of(rq) + 1)
		atomic_inc(&observer_wrong_cpu);
	s->observer_cpu = -1;
}

static void observer_switch(void *unused, unsigned int mode, struct task_struct *prev,
			    struct task_struct *next, struct rq *rq)
{
	struct eevdf_entity *s = eevdf_state(&prev->se);

	if (!READ_ONCE(observer_ready) || prev == next || !task_delayed(prev) ||
	    !task_on_rq_queued(prev) || !s->observer_cpu)
		return;
	atomic_inc(&observer_sleeps);
	if (s->observer_cpu != cpu_of(rq) + 1)
		atomic_inc(&observer_mismatch);
	if (!list_empty(&prev->se.group_node))
		atomic_inc(&observer_visible);
}

static int __init observer_init(void)
{
	if (register_trace_android_rvh_enqueue_task(observer_add, NULL) ||
	    register_trace_android_rvh_dequeue_task(observer_del, NULL) ||
	    register_trace_android_rvh_schedule(observer_switch, NULL))
		return -EINVAL;
	WRITE_ONCE(observer_ready, 1);
	return 0;
}
late_initcall(observer_init);
