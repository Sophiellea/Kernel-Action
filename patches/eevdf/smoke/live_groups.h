/* SPDX-License-Identifier: GPL-2.0-only */
/* Pure ACK QEMU only. /cg is mounted with +cpu, /cg/test stays untouched. */
#ifndef SMOKE_LIVE_GROUPS_H
#define SMOKE_LIVE_GROUPS_H

enum { GROUP_ROUNDS = 16, GROUP_ACTORS = 3 };

struct group_gate {
	int ready, round, done, quit;
};

static const char *const group_leaf[] = { "/cg/bore0", "/cg/bore1" };

static int group_signal(int *word)
{
	__atomic_add_fetch(word, 1, __ATOMIC_ACQ_REL);
	return syscall(SYS_futex, word, FUTEX_WAKE, GROUP_ACTORS, NULL, NULL, 0) >= 0;
}

/* No counter is reused. The leader starts a new round only after all
 * controllers finish and both tasks have been checked in the old one.
 */
static int group_wait(int *word, int goal)
{
	unsigned long long limit = live_ns(CLOCK_MONOTONIC) + 10000000000ULL;
	struct timespec timeout = { .tv_sec = 1 };

	for (;;) {
		int seen = __atomic_load_n(word, __ATOMIC_ACQUIRE);

		if (seen >= goal)
			return seen == goal;
		if (live_ns(CLOCK_MONOTONIC) >= limit)
			return 0;
		if (syscall(SYS_futex, word, FUTEX_WAIT, seen, &timeout, NULL, 0) &&
		    errno != EAGAIN && errno != EINTR && errno != ETIMEDOUT)
			return 0;
	}
}

static int group_pin(int cpu)
{
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	return !sched_setaffinity(0, sizeof(set), &set) && sched_getcpu() == cpu;
}

static int group_runner(struct group_gate *gate)
{
	volatile unsigned long v = 1;

	alarm(90);
	if (!group_pin(0) || setpriority(PRIO_PROCESS, 0, 0) ||
	    !group_signal(&gate->ready))
		return 101;
	while (!__atomic_load_n(&gate->quit, __ATOMIC_ACQUIRE))
		for (int i = 0; i < 16384; i++)
			v = v * 1664525UL + 1013904223UL;
	return sched_getcpu() == 0 ? 0 : 102;
}

static int group_write(int leaf, const char *name, int value)
{
	char path[64], buf[32];
	int fd, len, ok;

	snprintf(path, sizeof(path), "%s/%s", group_leaf[leaf], name);
	len = snprintf(buf, sizeof(buf), "%d", value);
	fd = open(path, O_WRONLY);
	if (fd < 0)
		return 0;
	ok = write(fd, buf, len) == len;
	return !close(fd) && ok;
}

/* The migration actor has stopped. The leaf must contain exactly one PID. */
static int group_value(int leaf, const char *name, int expected)
{
	char path[64];
	int value, extra, ok;
	FILE *fp;

	snprintf(path, sizeof(path), "%s/%s", group_leaf[leaf], name);
	fp = fopen(path, "r");
	if (!fp)
		return 0;
	ok = fscanf(fp, "%d%d", &value, &extra) == 1 && !ferror(fp) && feof(fp) &&
	     value == expected;
	fclose(fp);
	return ok;
}

static int group_share(int round, int leaf)
{
	/* Exact multiples of 25 round-trip through the ACK 1024/100 scale. */
	return round ? 50 + 75 * leaf + 25 * (round & 1) : 100;
}

static int group_nice(int round, int id)
{
	return round ? 1 + (round + 3 * id) % 7 : 0;
}

static int group_policy(int round, int id)
{
	return (id ^ (round & 1)) ? SCHED_IDLE : SCHED_OTHER;
}

/* Pin the three controllers separately on SMP. Renice and setscheduler
 * on a given PID are ordered to avoid competing writes to static_prio.
 */
static int group_actor(struct group_gate *gate, const pid_t *workers, int role, int cpus)
{
	struct sched_param param = { 0 };

	alarm(90);
	if (!group_pin((role + 1) % cpus) || !group_signal(&gate->ready))
		return 103;
	for (int round = 1; round <= GROUP_ROUNDS; round++) {
		if (!group_wait(&gate->round, round))
			return 104;
		for (int id = 0; id < 2; id++) {
			if (role == 0) {
				if (!group_write(id ^ (round & 1), "cgroup.procs", workers[id]))
					return 105;
			} else if (role == 1) {
				if (!group_write(id, "cpu.weight", group_share(round, id)))
					return 106;
			} else {
				if (setpriority(PRIO_PROCESS, workers[id], group_nice(round, id)) ||
				    sched_setscheduler(workers[id], group_policy(round, id), &param))
					return 107;
			}
		}
		if (!group_signal(&gate->done))
			return 108;
	}
	return 0;
}

/* Only the two runners can change their own CPU time here. Ensure the
 * restored OTHER task actually ran, and exercised BORE in every ON round.
 */
static int group_sample(pid_t pid, int cpus, unsigned int gen, int policy,
			int nice_val, int exercise)
{
	static const unsigned int weights[] = {
		1024, 820, 655, 526, 423, 335, 272, 215, 172, 137,
		110, 87, 70, 56, 45, 36, 29, 23, 18, 15
	};
	struct live_sched s = {0};
	unsigned long long end = live_ns(CLOCK_MONOTONIC) + 8000000000ULL;
	unsigned long long start = 0, elapsed = 0;
	clockid_t clock = CLOCK_MONOTONIC;

	if (getpriority(PRIO_PROCESS, pid) != nice_val || sched_getscheduler(pid) != policy)
		goto failed;
	if (exercise) {
		if (clock_getcpuclockid(pid, &clock))
			goto failed;
		start = live_ns(clock);
	}
	for (int i = 0; i < 4000 && live_ns(CLOCK_MONOTONIC) < end; i++) {
		unsigned int idx;

		if (exercise) {
			unsigned long long now = live_ns(clock);

			if (now < start)
				goto failed;
			elapsed = now - start;
			if (elapsed < ((gen & 1) ? 4000000ULL : 64000000ULL)) {
				usleep(2000);
				continue;
			}
		}
		if (!live_read(pid, &s) || !live_mode(&s, cpus, gen) || s.waiting ||
		    s.policy != policy || s.prio != 120 + nice_val ||
		    (!s.enabled && (s.q8 || s.burst)))
			goto failed;
		if (policy == SCHED_IDLE) {
			if (s.weight == (3U << 10))
				return 1;
			goto failed;
		}
		idx = nice_val + s.score;
		if (s.weight == (weights[idx < 19 ? idx : 19] << 10) &&
		    (!exercise || !s.enabled || (s.burst >= (1ULL << 25) && s.score >= 3)))
			return 1;
		/* A tick may separate the two lockless weight and penalty reads. */
		if (!s.enabled || elapsed > 128000000ULL || (!exercise && i >= 7))
			break;
		usleep(1000);
	}
failed:
	printf("BORE_LIVE_GROUPS_FAIL pid=%d expected=%u/%d/%d actual=%llu/%d/%d "
	       "cpu_ns=%llu burst_ns=%llu score=%u weight=%llu\n", pid, gen,
	       policy, nice_val, s.generation, s.policy, s.prio, elapsed, s.burst,
	       s.score, s.weight);
	return 0;
}

static int group_verify(const pid_t *workers, int cpus, int round)
{
	if (!live_verify_ctl(cpus, 2 + round))
		return 0;
	for (int id = 0; id < 2; id++) {
		int leaf = id ^ (round & 1);
		int policy = group_policy(round, id);

		if (!group_value(leaf, "cgroup.procs", workers[id]) ||
		    !group_value(leaf, "cpu.weight", group_share(round, leaf)) ||
		    !group_sample(workers[id], cpus, 2 + round, policy,
				  group_nice(round, id), round && policy == SCHED_OTHER))
			return 0;
	}
	return 1;
}

static void test_live_groups(int cpus)
{
	struct group_gate *gate;
	struct sched_param param = { 0 };
	pid_t children[2 + GROUP_ACTORS] = {0};
	int round = 0, leaves = 0, ok = 0;

	check(live_verify_ctl(cpus, 2), "BORE groups initial mode");
	gate = mmap(NULL, sizeof(*gate), PROT_READ | PROT_WRITE,
		    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	check(gate != MAP_FAILED, "BORE groups gate");
	for (int id = 0; id < 2; id++) {
		if (mkdir(group_leaf[id], 0755))
			goto out;
		leaves++;
		children[id] = fork();
		if (children[id] < 0)
			goto out;
		if (!children[id])
			_exit(group_runner(gate));
	}
	if (!group_wait(&gate->ready, 2))
		goto out;
	/* Seed one IDLE and one OTHER. Neither setup nor teardown is counted. */
	for (int id = 0; id < 2; id++)
		if (!group_write(id, "cgroup.procs", children[id]))
			goto out;
	if (sched_setscheduler(children[1], SCHED_IDLE, &param) ||
	    !group_verify(children, cpus, 0))
		goto out;
	for (int role = 0; role < GROUP_ACTORS; role++) {
		children[2 + role] = fork();
		if (children[2 + role] < 0)
			goto out;
		if (!children[2 + role]) {
			int rc = group_actor(gate, children, role, cpus);

			if (rc)
				printf("BORE_LIVE_GROUPS_FAIL role=%d rc=%d errno=%d\n",
				       role, rc, errno);
			_exit(rc);
		}
	}
	if (!group_wait(&gate->ready, 2 + GROUP_ACTORS))
		goto out;
	for (round = 1; round <= GROUP_ROUNDS; round++) {
		if (!group_signal(&gate->round) ||
		    !live_write((round & 1) ? "0" : "1", 0, cpus, 2 + round) ||
		    !group_wait(&gate->done, GROUP_ACTORS * round) ||
		    !group_verify(children, cpus, round))
			goto out;
	}
	if (sched_setscheduler(children[1], SCHED_OTHER, &param) ||
	    !group_sample(children[1], cpus, 2 + GROUP_ROUNDS, SCHED_OTHER,
			  group_nice(GROUP_ROUNDS, 1), 0))
		goto out;
	ok = 1;
out:
	if (!ok)
		printf("BORE_LIVE_GROUPS_FAIL round=%d errno=%d\n", round, errno);
	__atomic_store_n(&gate->quit, 1, __ATOMIC_RELEASE);
	for (int i = 0; i < 2 + GROUP_ACTORS; i++)
		if (children[i] > 0 && !live_reap(children[i], !ok))
			ok = 0;
	while (leaves)
		if (rmdir(group_leaf[--leaves]))
			ok = 0;
	check(!munmap(gate, sizeof(*gate)), "BORE groups munmap");
	check(ok && live_verify_ctl(cpus, 2 + GROUP_ROUNDS), "BORE groups exit");
	printf("BORE_LIVE_GROUPS_PASS transitions=%d moves=%d weights=%d renice=%d "
	       "idle=%d restores=%d generation=%d\n", GROUP_ROUNDS, 2 * GROUP_ROUNDS,
	       2 * GROUP_ROUNDS, 2 * GROUP_ROUNDS, GROUP_ROUNDS, GROUP_ROUNDS,
	       2 + GROUP_ROUNDS);
}

#endif
