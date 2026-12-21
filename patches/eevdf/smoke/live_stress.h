/* SPDX-License-Identifier: GPL-2.0-only */
/* QEMU init only. Run after the live switch and PI cases, starting ON. */
#ifndef SMOKE_LIVE_STRESS_H
#define SMOKE_LIVE_STRESS_H

enum {
	STRESS_START = 4, STRESS_ROUNDS = 128,
	STRESS_END = STRESS_START + STRESS_ROUNDS,
	STRESS_SLEEPERS = 72, STRESS_BUSY = 8, STRESS_ACTORS = 4,
};

struct stress_sync {
	int round, completions, writes, moves;
	int ready, stop, park;
};

/* Monotonic counters. FUTEX_WAIT compares again when entering the kernel. */
static int stress_wait(int *word, int target)
{
	struct timespec timeout = { .tv_sec = 1 };
	unsigned long long end = live_ns(CLOCK_MONOTONIC) + 15000000000ULL;

	for (;;) {
		int seen = __atomic_load_n(word, __ATOMIC_ACQUIRE);

		if (seen >= target)
			return seen == target;
		if (live_ns(CLOCK_MONOTONIC) >= end) {
			printf("BORE_STRESS_TIMEOUT seen=%d target=%d\n", seen, target);
			return 0;
		}
		if (syscall(SYS_futex, word, FUTEX_WAIT, seen, &timeout, NULL, 0) &&
		    errno != EAGAIN && errno != ETIMEDOUT && errno != EINTR)
			return 0;
	}
}

static int stress_signal(int *word)
{
	__atomic_add_fetch(word, 1, __ATOMIC_ACQ_REL);
	return syscall(SYS_futex, word, FUTEX_WAKE, STRESS_ACTORS, NULL, NULL, 0) >= 0;
}

static int stress_pin(int cpu)
{
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	return !sched_setaffinity(0, sizeof(set), &set) && sched_getcpu() == cpu;
}

/* Only sample at a barrier. A tick can still split the weight and Q8 reads
 * for a running ON task, so retry that pair only.
 */
static int stress_sample(pid_t pid, int cpus, unsigned int gen, int parked)
{
	struct live_sched s;

	for (int i = 0; i < 8; i++) {
		if (!live_read(pid, &s) || !live_mode(&s, cpus, gen) ||
		    s.waiting != (unsigned int)parked ||
		    ((!s.enabled || parked) && (s.burst || s.q8)))
			break;
		if (live_weight(&s))
			return 1;
		if (!s.enabled || parked)
			break;
	}
	printf("BORE_STRESS_SAMPLE_FAIL pid=%d gen=%u parked=%d\n", pid, gen, parked);
	return 0;
}

/* Check for retained delayed leaves before the first sweep, so these
 * 72 blocked waiters exceed the 64-entry off-rq batch.
 */
static int stress_parked(pid_t pid)
{
	char path[64], line[256];
	struct live_sched s;
	unsigned int delayed = 1;
	unsigned long long voluntary = 0;
	char state = '?';
	FILE *fp;

	if (!live_read(pid, &s) || !s.waiting || s.generation != STRESS_START)
		return 0;
	/* The wait flag is set before schedule(). Also require a blocked
	 * task and a completed voluntary context switch, then check delayed.
	 */
	snprintf(path, sizeof(path), "/proc/%d/status", pid);
	fp = fopen(path, "r");
	if (!fp)
		return 0;
	while (fgets(line, sizeof(line), fp))
		if (sscanf(line, "State: %c", &state) == 1)
			break;
	fclose(fp);
	if (state != 'S')
		return 0;
	snprintf(path, sizeof(path), "/proc/%d/sched", pid);
	fp = fopen(path, "r");
	if (!fp)
		return 0;
	while (fgets(line, sizeof(line), fp)) {
		if (sscanf(line, "eevdf.delayed : %u", &delayed) == 1)
			continue;
		if (sscanf(line, "nr_voluntary_switches : %llu", &voluntary) == 1)
			continue;
	}
	fclose(fp);
	return !delayed && voluntary > 0;
}

static int stress_sleeper(struct stress_sync *sync, int cpus)
{
	struct timespec timeout = { .tv_sec = 100 };

	alarm(105);
	if (!stress_pin(0) || setpriority(PRIO_PROCESS, 0, 0))
		return 81;
	if (syscall(SYS_futex, &sync->park, FUTEX_WAIT, 0, &timeout, NULL, 0))
		return 82;
	return stress_sample(getpid(), cpus, STRESS_END, 0) ? 0 : 83;
}

static int stress_busy(struct stress_sync *sync)
{
	volatile unsigned long v = 1;

	alarm(105);
	if (!stress_pin(0) || setpriority(PRIO_PROCESS, 0, 0) || !stress_signal(&sync->ready))
		return 84;
	while (!__atomic_load_n(&sync->stop, __ATOMIC_ACQUIRE))
		for (int i = 0; i < 16384; i++)
			v = v * 1664525UL + 1013904223UL;
	return sched_getcpu() == 0 ? 0 : 85;
}

/* Both writers request the same value each round. Either serialization
 * must advance the generation exactly once. Fork and affinity changes
 * share their start gate. Inspect the child and mover only after both
 * writes finish, before allowing any of the next round's writes.
 */
static int stress_actor(struct stress_sync *sync, int role, int cpus)
{
	alarm(105);
	if (!stress_pin(role == 1 ? cpus - 1 : 0) || setpriority(PRIO_PROCESS, 0, 0) ||
	    !stress_signal(&sync->ready))
		return 86;
	for (int i = 1; i <= STRESS_ROUNDS; i++) {
		unsigned int gen = STRESS_START + i;

		if (!stress_wait(&sync->round, i))
			return 87;
		if (role < 2) {
			if (!live_write((gen & 1) ? "0" : "1", 0, cpus, gen) ||
			    !stress_signal(&sync->writes))
				return 88;
		} else if (role == 2) {
			int src = sched_getcpu();

			if (src != (i - 1) % cpus || !stress_pin(i % cpus))
				return 89;
			if (src != i % cpus)
				__atomic_add_fetch(&sync->moves, 1, __ATOMIC_RELAXED);
			if (!stress_wait(&sync->writes, 2 * i) ||
			    !stress_sample(getpid(), cpus, gen, 0))
				return 90;
		} else {
			int status;
			pid_t p = fork();

			if (!p) {
				alarm(20);
				_exit(stress_wait(&sync->writes, 2 * i) &&
				      stress_sample(getpid(), cpus, gen, 0) ? 0 : 91);
			}
			if (p < 0 || waitpid(p, &status, 0) != p ||
			    !WIFEXITED(status) || WEXITSTATUS(status))
				return 92;
		}
		if (!stress_signal(&sync->completions))
			return 93;
	}
	return 0;
}

static void test_live_stress(int cpus)
{
	struct stress_sync *sync;
	pid_t sleepers[STRESS_SLEEPERS], busy[STRESS_BUSY], actors[STRESS_ACTORS];
	unsigned long long end;
	int moves;

	check(live_verify_ctl(cpus, STRESS_START), "BORE stress initial mode");
	sync = mmap(NULL, sizeof(*sync), PROT_READ | PROT_WRITE,
		    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	check(sync != MAP_FAILED, "BORE stress shared");
	for (int i = 0; i < STRESS_SLEEPERS; i++) {
		sleepers[i] = fork();
		check(sleepers[i] >= 0, "BORE stress sleeper");
		if (!sleepers[i])
			_exit(stress_sleeper(sync, cpus));
	}
	for (int i = 0; i < STRESS_BUSY; i++) {
		busy[i] = fork();
		check(busy[i] >= 0, "BORE stress busy");
		if (!busy[i])
			_exit(stress_busy(sync));
	}
	end = live_ns(CLOCK_MONOTONIC) + 15000000000ULL;
	for (int i = 0; i < STRESS_SLEEPERS; i++) {
		while (!stress_parked(sleepers[i])) {
			check(live_ns(CLOCK_MONOTONIC) < end, "BORE stress park timeout");
			usleep(2000);
		}
	}
	for (int i = 0; i < STRESS_ACTORS; i++) {
		actors[i] = fork();
		check(actors[i] >= 0, "BORE stress actor");
		if (!actors[i]) {
			int rc = stress_actor(sync, i, cpus);

			if (rc)
				printf("BORE_STRESS_ACTOR_FAIL role=%d rc=%d\n", i, rc);
			_exit(rc);
		}
	}
	check(stress_wait(&sync->ready, STRESS_BUSY + STRESS_ACTORS), "BORE stress ready");
	for (int i = 0; i < STRESS_SLEEPERS; i++)
		check(stress_parked(sleepers[i]), "BORE stress parked recheck");
	for (int i = 1; i <= STRESS_ROUNDS; i++) {
		unsigned int gen = STRESS_START + i;

		if (!stress_signal(&sync->round) ||
		    !stress_wait(&sync->completions, STRESS_ACTORS * i) ||
		    !live_verify_ctl(cpus, gen)) {
			printf("BORE_STRESS_ROUND_FAIL round=%d gen=%u\n", i, gen);
			stop(0);
		}
		if (i <= 2 || i >= STRESS_ROUNDS - 1) {
			for (int j = 0; j < STRESS_SLEEPERS; j++)
				check(stress_sample(sleepers[j], cpus, gen, 1), "BORE stress parked");
			for (int j = 0; j < STRESS_BUSY; j++)
				check(stress_sample(busy[j], cpus, gen, 0), "BORE stress queued");
		} else {
			check(stress_sample(sleepers[i % STRESS_SLEEPERS], cpus, gen, 1),
			      "BORE stress waiter");
			check(stress_sample(busy[i % STRESS_BUSY], cpus, gen, 0),
			      "BORE stress running");
		}
	}
	__atomic_store_n(&sync->stop, 1, __ATOMIC_RELEASE);
	check(syscall(SYS_futex, &sync->park, FUTEX_WAKE, STRESS_SLEEPERS, NULL, NULL, 0) ==
	      STRESS_SLEEPERS, "BORE stress wake count");
	for (int i = 0; i < STRESS_ACTORS; i++)
		check(live_reap(actors[i], 0), "BORE stress actor exit");
	for (int i = 0; i < STRESS_BUSY; i++)
		check(live_reap(busy[i], 0), "BORE stress busy exit");
	for (int i = 0; i < STRESS_SLEEPERS; i++)
		check(live_reap(sleepers[i], 0), "BORE stress wake exit");
	moves = __atomic_load_n(&sync->moves, __ATOMIC_ACQUIRE);
	check(moves == (cpus == 1 ? 0 : STRESS_ROUNDS), "BORE stress migrations");
	check(!munmap(sync, sizeof(*sync)), "BORE stress munmap");
	check(live_verify_ctl(cpus, STRESS_END), "BORE stress final mode");
	printf("BORE_LIVE_STRESS_PASS transitions=%d writers=2 writes=%d forks=%d "
	       "migrations=%d sleepers=%d busy=%d generation=%d\n",
	       STRESS_ROUNDS, 2 * STRESS_ROUNDS, STRESS_ROUNDS, moves,
	       STRESS_SLEEPERS, STRESS_BUSY, STRESS_END);
}

#endif
