/* SPDX-License-Identifier: GPL-2.0-only */
/* QEMU-only. Include after live_switch.h, before moving tasks into cgroups. */
#ifndef SMOKE_LIVE_PI_H
#define SMOKE_LIVE_PI_H

struct live_pi_lock {
	unsigned int word;
	int armed;
};

/* ACK maps SCHED_FIFO priority 1 to effective priority 100 - 1 - 1. */
enum { LIVE_PI_PRIO = 98 };

static int live_pi_donor(struct live_pi_lock *lock)
{
	struct sched_param param = { .sched_priority = 1 };
	unsigned int word;

	alarm(12);
	while (!__atomic_load_n(&lock->armed, __ATOMIC_ACQUIRE))
		usleep(1000);
	if (sched_setscheduler(0, SCHED_FIFO, &param))
		return 81;
	if (syscall(SYS_futex, &lock->word, FUTEX_LOCK_PI, 0, NULL, NULL, 0))
		return 82;
	word = __atomic_load_n(&lock->word, __ATOMIC_ACQUIRE);
	if ((word & (FUTEX_TID_MASK | FUTEX_OWNER_DIED)) != (unsigned int)getpid())
		return 83;
	if (syscall(SYS_futex, &lock->word, FUTEX_UNLOCK_PI, 0, NULL, NULL, 0))
		return 84;
	return 0;
}

/* Immediately after deboost a tick can straddle the score and weight reads.
 * Check again after a full CPU burst in each mode, including restored ON.
 */
static int live_pi_fair(int cpus, unsigned int gen, int busy, struct live_sched *s)
{
	volatile unsigned long v = 1;
	unsigned long long start = live_ns(CLOCK_THREAD_CPUTIME_ID);

	if (!start)
		return 0;
	for (int i = 0; i < 8; i++) {
		if (busy) {
			do {
				for (int j = 0; j < 65536; j++)
					v = v * 1664525UL + 1013904223UL;
			} while (live_ns(CLOCK_THREAD_CPUTIME_ID) - start < 64000000ULL);
		}
		if (!live_read(getpid(), s) || !live_mode(s, cpus, gen) || s->waiting)
			return 0;
		if (live_weight(s) && (s->enabled ?
		    (!busy || (s->burst >= (1ULL << 25) && s->score >= 3)) :
		    (!s->burst && !s->q8)))
			return 1;
	}
	return 0;
}

static int live_pi_boosted(struct live_pi_lock *lock, pid_t donor, int cpus,
			   unsigned int gen, struct live_sched *owner, struct live_sched *rt)
{
	unsigned int contended = (unsigned int)getpid() | FUTEX_WAITERS;

	return __atomic_load_n(&lock->word, __ATOMIC_ACQUIRE) == contended &&
	       live_read(getpid(), owner) && live_mode(owner, cpus, gen) &&
	       owner->policy == SCHED_OTHER && owner->prio == LIVE_PI_PRIO &&
	       live_read(donor, rt) && live_mode(rt, cpus, gen) &&
	       rt->policy == SCHED_FIFO && rt->prio == LIVE_PI_PRIO &&
	       __atomic_load_n(&lock->word, __ATOMIC_ACQUIRE) == contended;
}

static int live_pi_owner(struct live_pi_lock *lock, pid_t donor, int cpus, unsigned int gen)
{
	struct live_sched start, before, after, rt, released, end;
	unsigned long long limit;

	alarm(12);
	if (setpriority(PRIO_PROCESS, 0, 0) ||
	    syscall(SYS_futex, &lock->word, FUTEX_LOCK_PI, 0, NULL, NULL, 0))
		return 85;
	if (!live_pi_fair(cpus, gen - 1, 1, &start))
		return 86;
	/* Do not block behind a fair controller after receiving RT priority.
	 * The owner performs the switch itself, also on single-vCPU boots.
	 */
	limit = live_ns(CLOCK_MONOTONIC) + 3000000000ULL;
	__atomic_store_n(&lock->armed, 1, __ATOMIC_RELEASE);
	while (!live_pi_boosted(lock, donor, cpus, gen - 1, &before, &rt)) {
		if (live_ns(CLOCK_MONOTONIC) >= limit)
			return 87;
	}
	if (!live_write((gen & 1) ? "0" : "1", 0, cpus, gen))
		return 88;
	if (!live_pi_boosted(lock, donor, cpus, gen, &after, &rt) ||
	    after.q8 || after.burst)
		return 89;
	if (syscall(SYS_futex, &lock->word, FUTEX_UNLOCK_PI, 0, NULL, NULL, 0))
		return 90;
	if (!live_pi_fair(cpus, gen, 0, &released))
		return 91;
	if (!live_pi_fair(cpus, gen, 1, &end))
		return 92;
	printf("BORE_LIVE_PI gen=%u owner_prio=%d boost_before=%d boost_after=%d "
	       "waiter_prio=%d release_prio=%d start_score=%u start_weight=%llu "
	       "end_score=%u end_weight=%llu\n", gen, start.prio, before.prio,
	       after.prio, rt.prio, released.prio, start.score, start.weight,
	       end.score, end.weight);
	return 0;
}

static void test_live_pi(int cpus)
{
	struct live_pi_lock *lock;

	check(live_verify_ctl(cpus, 2), "BORE PI initial state");
	lock = mmap(NULL, sizeof(*lock), PROT_READ | PROT_WRITE,
		    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	check(lock != MAP_FAILED, "BORE PI shared lock");
	for (unsigned int gen = 3; gen <= 4; gen++) {
		pid_t donor, owner;
		int rc, owner_ok, donor_ok;

		__atomic_store_n(&lock->armed, 0, __ATOMIC_RELEASE);
		donor = fork();
		check(donor >= 0, "BORE PI donor fork");
		if (!donor) {
			rc = live_pi_donor(lock);
			if (rc)
				printf("BORE_LIVE_PI_DONOR_FAIL gen=%u rc=%d errno=%d\n",
				       gen, rc, errno);
			_exit(rc);
		}
		owner = fork();
		if (!owner) {
			rc = live_pi_owner(lock, donor, cpus, gen);
			if (rc)
				printf("BORE_LIVE_PI_OWNER_FAIL gen=%u rc=%d errno=%d\n",
				       gen, rc, errno);
			_exit(rc);
		}
		owner_ok = live_reap(owner, 0);
		donor_ok = live_reap(donor, !owner_ok);
		if (!owner_ok || !donor_ok || __atomic_load_n(&lock->word, __ATOMIC_ACQUIRE) ||
		    !live_verify_ctl(cpus, gen)) {
			printf("BORE_LIVE_PI_FAIL gen=%u owner=%d donor=%d\n",
			       gen, owner_ok, donor_ok);
			stop(0);
		}
	}
	check(!munmap(lock, sizeof(*lock)), "BORE PI munmap");
	puts("BORE_LIVE_PI_PASS boosts=2 releases=2 generation=4");
}

#endif
