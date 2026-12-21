/* SPDX-License-Identifier: GPL-2.0-only */
/* Four-vCPU ACK QEMU init. Include after live_switch.h. */
#ifndef SMOKE_LIVE_INHERIT_H
#define SMOKE_LIVE_INHERIT_H

struct inherit_child {
	struct live_sched sched;
	unsigned long long cpu_ns;
};

struct inherit_case {
	int resume, release, failed;
	pid_t anchor, first;
	unsigned long before_blocks;
	unsigned long long cpu_ns, anchor_age, window;
	struct live_sched yielded, before, asleep, resumed;
	struct inherit_child positive, negative;
};

static int inherit_pin(int cpu)
{
	cpu_set_t mask;

	CPU_ZERO(&mask);
	CPU_SET(cpu, &mask);
	return !sched_setaffinity(0, sizeof(mask), &mask) && sched_getcpu() == cpu;
}

static int inherit_wait(int *gate)
{
	const struct timespec timeout = { .tv_sec = 12 };

	return syscall(SYS_futex, gate, FUTEX_WAIT, 0, &timeout, NULL, 0) == 0 &&
	       __atomic_load_n(gate, __ATOMIC_ACQUIRE) == 1;
}

static int inherit_wake(int *gate, int count)
{
	__atomic_store_n(gate, 1, __ATOMIC_RELEASE);
	return syscall(SYS_futex, gate, FUTEX_WAKE, count, NULL, NULL, 0) == count;
}

/* A futex flag can precede schedule(). Require an interruptible sleep
 * and a completed voluntary switch as well as the scheduler snapshot.
 */
static int inherit_blocked(pid_t pid, int cpus, unsigned int gen, int reset,
			   unsigned long before, struct live_sched *s)
{
	char path[64], line[256], state = '?';
	unsigned long switches = 0;
	FILE *fp;

	if (!live_read(pid, s) || !live_mode(s, cpus, gen) || !s->waiting ||
	    !live_weight(s) || s->burst || (reset && s->q8))
		return 0;
	snprintf(path, sizeof(path), "/proc/%d/status", pid);
	fp = fopen(path, "r");
	if (!fp)
		return 0;
	while (fgets(line, sizeof(line), fp)) {
		if (sscanf(line, "State: %c", &state) == 1)
			continue;
		if (sscanf(line, "voluntary_ctxt_switches: %lu", &switches) == 1)
			continue;
	}
	fclose(fp);
	return state == 'S' && switches > before;
}

static int inherit_all_blocked(struct inherit_case *t, pid_t parent, pid_t first,
			       int cpus, unsigned int gen, int reset)
{
	struct live_sched tmp;

	return inherit_blocked(parent, cpus, gen, reset, t->before_blocks,
			       reset ? &tmp : &t->asleep) &&
	       inherit_blocked(t->anchor, cpus, gen, reset, 0, &tmp) &&
	       inherit_blocked(first, cpus, gen, reset, 0, &tmp);
}

/* The child's entire thread CPU time, including the read, must still be
 * below the 2^23 ns threshold for earning any penalty of its own.
 */
static int inherit_newborn(struct inherit_child *c, int cpus, unsigned int gen, int positive)
{
	struct live_sched *s = &c->sched;

	if (!live_read(getpid(), s))
		return 0;
	c->cpu_ns = live_ns(CLOCK_THREAD_CPUTIME_ID);
	return c->cpu_ns && c->cpu_ns < 8000000ULL && s->burst < 8000000ULL &&
	       live_mode(s, cpus, gen) && !s->waiting && live_weight(s) &&
	       (positive ? s->q8 > 0 : s->q8 == 0);
}

static int inherit_old_child(struct inherit_case *t, int cpus, unsigned int gen, int first)
{
	struct live_sched s;

	alarm(15);
	if (first && !inherit_newborn(&t->positive, cpus, gen, 1))
		return 161;
	if (!inherit_pin(first ? 3 : 2) || !inherit_wait(&t->release))
		return 162;
	return live_read(getpid(), &s) && live_mode(&s, cpus, gen + 2) && !s.waiting ? 0 : 163;
}

static int inherit_prepare(struct inherit_case *t, int cpus, unsigned int gen,
			   unsigned long long *anchor_time)
{
	unsigned long long start, now, limit = live_ns(CLOCK_MONOTONIC) + 3000000000ULL;
	volatile unsigned long v = 1;
	struct live_sched s;

	while (!inherit_blocked(t->anchor, cpus, gen, 0, 0, &s)) {
		if (live_ns(CLOCK_MONOTONIC) >= limit)
			return 0;
		usleep(1000);
	}
	*anchor_time = live_ns(CLOCK_MONOTONIC);
	/* Age out any pre-existing 75 ms cache before the measured pair.
	 * The direct child stays parked, making this parent a subtree hub.
	 */
	if (!*anchor_time || usleep(90000) ||
	    !inherit_blocked(t->anchor, cpus, gen, 1, 0, &s))
		return 0;
	start = live_ns(CLOCK_THREAD_CPUTIME_ID);
	do {
		for (int i = 0; i < 16384; i++)
			v = v * 1664525UL + 1013904223UL;
		now = live_ns(CLOCK_THREAD_CPUTIME_ID);
		if (!now || now < start)
			return 0;
	} while (now - start < 64000000ULL);
	t->cpu_ns = now - start;
	/* yield_task_fair() settles the burst even with no other runnable
	 * task on CPU 1. The observed Q8 is public penalty, not a cache hit.
	 */
	return !sched_yield() && live_read(getpid(), &t->yielded) &&
	       live_mode(&t->yielded, cpus, gen) && live_weight(&t->yielded) &&
	       !t->yielded.waiting && t->yielded.burst < 8000000ULL && t->yielded.q8;
}

static int inherit_parent(struct inherit_case *t, int cpus, unsigned int gen)
{
	unsigned long long anchor_time, begin, end;
	pid_t kids[3] = {0};
	struct rusage usage;
	int rc = 164;

	alarm(18);
	if (!inherit_pin(1) || setpriority(PRIO_PROCESS, 0, 0))
		goto out;
	kids[0] = fork();
	if (!kids[0])
		_exit(inherit_old_child(t, cpus, gen, 0));
	if (kids[0] < 0)
		goto out;
	t->anchor = kids[0];
	rc = 165;
	if (!inherit_prepare(t, cpus, gen, &anchor_time))
		goto out;
	begin = live_ns(CLOCK_MONOTONIC);
	if (begin < anchor_time || begin - anchor_time < 80000000ULL)
		goto out;
	t->anchor_age = begin - anchor_time;
	kids[1] = fork();
	if (!kids[1])
		_exit(inherit_old_child(t, cpus, gen, 1));
	rc = 166;
	if (kids[1] < 0 || !live_read(getpid(), &t->before) ||
	    !live_mode(&t->before, cpus, gen) || t->before.waiting ||
	    getrusage(RUSAGE_THREAD, &usage) || usage.ru_nvcsw < 0)
		goto out;
	t->before_blocks = usage.ru_nvcsw;
	__atomic_store_n(&t->first, kids[1], __ATOMIC_RELEASE);
	/* Let PID 1 verify all three tasks while they cannot accumulate
	 * new burst time. Only this parent wakes before the second fork.
	 */
	rc = 167;
	if (!inherit_wait(&t->resume) || !live_read(getpid(), &t->resumed) ||
	    !live_mode(&t->resumed, cpus, gen + 2) || !live_weight(&t->resumed) ||
	    t->resumed.waiting || t->resumed.q8 || t->resumed.burst >= 8000000ULL)
		goto out;
	kids[2] = fork();
	if (!kids[2]) {
		alarm(5);
		_exit(inherit_newborn(&t->negative, cpus, gen + 2, 0) ? 0 : 168);
	}
	end = live_ns(CLOCK_MONOTONIC);
	rc = 169;
	if (kids[2] < 0 || end <= begin || !inherit_wake(&t->release, 2))
		goto out;
	t->window = end - begin;
	rc = 0;
out:
	if (rc)
		__atomic_store_n(&t->failed, rc, __ATOMIC_RELEASE);
	for (int i = 0; i < 3; i++)
		if (kids[i] > 0 && !live_reap(kids[i], rc != 0) && !rc)
			rc = 170;
	return rc;
}

static int inherit_switch(struct inherit_case *t, pid_t parent, int cpus, unsigned int gen)
{
	unsigned long long end = live_ns(CLOCK_MONOTONIC) + 5000000000ULL;
	pid_t first;

	for (;;) {
		if (__atomic_load_n(&t->failed, __ATOMIC_ACQUIRE) ||
		    live_ns(CLOCK_MONOTONIC) >= end)
			return 0;
		first = __atomic_load_n(&t->first, __ATOMIC_ACQUIRE);
		if (first > 0 && inherit_all_blocked(t, parent, first, cpus, gen, 0))
			break;
		usleep(1000);
	}
	return live_write("0", 0, cpus, gen + 1) &&
	       inherit_all_blocked(t, parent, first, cpus, gen + 1, 1) &&
	       live_write("1", 0, cpus, gen + 2) &&
	       inherit_all_blocked(t, parent, first, cpus, gen + 2, 1) &&
	       inherit_wake(&t->resume, 1);
}

static void test_inherit(int cpus, unsigned int gen)
{
	struct inherit_case *t;
	pid_t parent;
	int ok;

	check(cpus == 4 && !(gen & 1) && live_verify_ctl(cpus, gen), "BORE inherit entry");
	t = mmap(NULL, sizeof(*t), PROT_READ | PROT_WRITE,
		 MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	check(t != MAP_FAILED, "BORE inherit shared");
	parent = fork();
	if (!parent)
		_exit(inherit_parent(t, cpus, gen));
	ok = parent > 0 && inherit_switch(t, parent, cpus, gen);
	if (!ok) {
		/* Abort the waiting parent and give it a chance to reap its children. */
		__atomic_store_n(&t->resume, -1, __ATOMIC_RELEASE);
		syscall(SYS_futex, &t->resume, FUTEX_WAKE, 1, NULL, NULL, 0);
	}
	if (!live_reap(parent, 0) || !ok || !live_verify_ctl(cpus, gen + 2)) {
		printf("BORE_INHERIT_FAIL gen=%u stage=%d switch=%d yield_q8=%u "
		       "positive=%llu/%llu/%u negative=%llu/%llu/%u\n",
		       gen, t->failed, ok, t->yielded.q8, t->positive.cpu_ns,
		       t->positive.sched.burst, t->positive.sched.q8, t->negative.cpu_ns,
		       t->negative.sched.burst, t->negative.sched.q8);
		munmap(t, sizeof(*t));
		stop(0);
	}
	printf("BORE_INHERIT_POS gen=%u cpu_ns=%llu yield_q8=%u child_cpu_ns=%llu "
	       "child_burst_ns=%llu child_q8=%u child_weight=%llu\n",
	       gen, t->cpu_ns, t->yielded.q8, t->positive.cpu_ns, t->positive.sched.burst,
	       t->positive.sched.q8, t->positive.sched.weight);
	printf("BORE_INHERIT_SLEEP gen=%u anchor_age_ns=%llu before_q8=%u before_burst_ns=%llu "
	       "after_q8=%u after_burst_ns=%llu waiting=%u\n",
	       gen, t->anchor_age, t->before.q8, t->before.burst, t->asleep.q8,
	       t->asleep.burst, t->asleep.waiting);
	printf("BORE_INHERIT_NEG gen=%u parent_burst_ns=%llu child_cpu_ns=%llu "
	       "child_burst_ns=%llu child_q8=%u child_weight=%llu\n",
	       gen + 2, t->resumed.burst, t->negative.cpu_ns, t->negative.sched.burst,
	       t->negative.sched.q8, t->negative.sched.weight);
	/* The interval bounds the two measured fork calls. It does not
	 * identify a specific cache hit, even if shorter than 75 ms.
	 */
	printf("BORE_INHERIT_PASS transitions=2 parked=3 window_ns=%llu generation=%u\n",
	       t->window, gen + 2);
	check(!munmap(t, sizeof(*t)), "BORE inherit munmap");
}

#endif
