/* SPDX-License-Identifier: GPL-2.0-only */
/* Isolated four-vCPU ACK QEMU init. Include after live_switch.h. */
#ifndef SMOKE_LIVE_LONG_H
#define SMOKE_LIVE_LONG_H

enum {
	LONG_GEN0 = 22, LONG_ROUNDS = 1000, LONG_FINAL = LONG_GEN0 + LONG_ROUNDS,
};

struct long_window {
	unsigned long long begin, end;
	int round;
};

struct long_gate {
	int ready, launch, finished;
	int park, quit;
	struct long_window writer[2];
};

static int long_pin(int cpu)
{
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	return !sched_setaffinity(0, sizeof(set), &set) && sched_getcpu() == cpu &&
	       !setpriority(PRIO_PROCESS, 0, 0) && sched_getscheduler(0) == SCHED_OTHER;
}

/* Monotonic counters. The second completion publishes both writers'
 * samples, and neither sample may be reused until the next launch.
 */
static int long_signal(int *word)
{
	__atomic_add_fetch(word, 1, __ATOMIC_ACQ_REL);
	return syscall(SYS_futex, word, FUTEX_WAKE, 2, NULL, NULL, 0) >= 0;
}

static int long_wait(int *word, int target)
{
	const struct timespec timeout = { .tv_sec = 1 };
	unsigned long long limit = live_ns(CLOCK_MONOTONIC) + 8000000000ULL;

	for (;;) {
		int seen = __atomic_load_n(word, __ATOMIC_ACQUIRE);

		if (seen >= target)
			return seen == target;
		if (live_ns(CLOCK_MONOTONIC) >= limit)
			return 0;
		if (syscall(SYS_futex, word, FUTEX_WAIT, seen, &timeout, NULL, 0) &&
		    errno != EAGAIN && errno != EINTR && errno != ETIMEDOUT)
			return 0;
	}
}

/* Each writer opens a fresh fd before the common launch gate. Both
 * request the same change, so either write order must advance by one.
 */
static int long_writer(struct long_gate *gate, int id, int cpus)
{
	alarm(120);
	if (!long_pin(1 + id))
		return 131;
	for (int round = 1; round <= LONG_ROUNDS; round++) {
		unsigned int gen = LONG_GEN0 + round;
		const char value = (gen & 1) ? '0' : '1';
		struct long_window w = { .round = round };
		ssize_t rc;
		int fd = open(LIVE_CTL, O_WRONLY);

		if (fd < 0)
			return 132;
		if (!long_signal(&gate->ready) || !long_wait(&gate->launch, round) ||
		    sched_getcpu() != 1 + id) {
			close(fd);
			return 133;
		}
		w.begin = live_ns(CLOCK_MONOTONIC);
		rc = write(fd, &value, 1);
		w.end = live_ns(CLOCK_MONOTONIC);
		if (close(fd) || rc != 1 || !w.begin || w.end < w.begin ||
		    sched_getcpu() != 1 + id || !live_verify_ctl(cpus, gen))
			return 134;
		gate->writer[id] = w;
		if (!long_signal(&gate->finished))
			return 135;
	}
	return 0;
}

static int long_busy(struct long_gate *gate)
{
	volatile unsigned long v = 1;

	alarm(120);
	if (!long_pin(3))
		return 136;
	while (!__atomic_load_n(&gate->quit, __ATOMIC_ACQUIRE))
		for (int i = 0; i < 16384; i++)
			v = v * 1664525UL + 1013904223UL;
	return sched_getcpu() == 3 ? 0 : 137;
}

static int long_waiter(struct long_gate *gate, int cpus)
{
	const struct timespec timeout = { .tv_sec = 115 };
	struct live_sched s;

	alarm(120);
	if (!long_pin(3))
		return 138;
	if (syscall(SYS_futex, &gate->park, FUTEX_WAIT, 0, &timeout, NULL, 0))
		return 139;
	if (!live_read(getpid(), &s) || !live_mode(&s, cpus, LONG_FINAL) || s.waiting)
		return 140;
	return 0;
}

static int long_state(pid_t pid, char expected)
{
	char path[64], buf[256], *p;
	int fd;
	ssize_t len;

	snprintf(path, sizeof(path), "/proc/%d/stat", pid);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return 0;
	len = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (len <= 0)
		return 0;
	buf[len] = 0;
	p = strrchr(buf, ')');
	return p && p[1] == ' ' && p[2] == expected;
}

/* One uninterrupted futex wait spans all 1000 changes. No assumption
 * about inherited penalty is made until the very first reset.
 */
static int long_parked(pid_t pid, int cpus, unsigned int gen)
{
	struct live_sched s;

	return live_read(pid, &s) && live_mode(&s, cpus, gen) && s.waiting &&
	       long_state(pid, 'S') && live_weight(&s) &&
	       (gen == LONG_GEN0 || (!s.burst && !s.q8));
}

/* Verify every epoch, but only hold ON long enough for a fresh penalty
 * at entry and every hundred changes. The following OFF must erase it.
 */
static int long_running(pid_t pid, int cpus, int round)
{
	unsigned int gen = LONG_GEN0 + round;
	int hold = !(round % 100);
	unsigned long long start = 0, end = live_ns(CLOCK_MONOTONIC) + 4000000000ULL;
	clockid_t cpu = CLOCK_MONOTONIC;

	if (hold) {
		if (clock_getcpuclockid(pid, &cpu))
			return 0;
		start = live_ns(cpu);
	}
	for (int i = 0; i < 2000 && live_ns(CLOCK_MONOTONIC) < end; i++) {
		struct live_sched s;

		if (hold) {
			unsigned long long now = live_ns(cpu);

			if (now < start)
				return 0;
			if (now - start < 64000000ULL) {
				usleep(2000);
				continue;
			}
		}
		if (!live_read(pid, &s) || !live_mode(&s, cpus, gen) || s.waiting ||
		    !long_state(pid, 'R') || (!s.enabled && (s.q8 || s.burst)))
			return 0;
		if (live_weight(&s) && (!hold || (s.burst >= (1ULL << 25) && s.score >= 3)))
			return 1;
		/* A tick may separate a running task's lockless weight and Q8 reads. */
		if (!s.enabled || (!hold && i >= 7))
			return 0;
		usleep(1000);
	}
	return 0;
}

/* Two guest-wide observations, with zero denoting unavailable data.
 * There is no threshold or leak verdict based on these readings.
 */
static unsigned long long long_available(void)
{
	unsigned long long kb = 0;
	char line[128];
	FILE *fp = fopen("/proc/meminfo", "r");

	if (!fp)
		return 0;
	while (fgets(line, sizeof(line), fp))
		if (sscanf(line, "MemAvailable: %llu kB", &kb) == 1)
			break;
	fclose(fp);
	return kb;
}

static void test_live_long(int cpus)
{
	struct long_gate *gate;
	pid_t children[4] = {0};
	unsigned long long before, end, limit;
	int overlaps = 0, round = 0, ok = 0;
	const char *stage = "fork";

	check(cpus == 4 && sysconf(_SC_NPROCESSORS_ONLN) == cpus &&
	      live_verify_ctl(cpus, LONG_GEN0), "BORE long entry");
	before = long_available();
	end = live_ns(CLOCK_MONOTONIC) + 100000000000ULL;
	gate = mmap(NULL, sizeof(*gate), PROT_READ | PROT_WRITE,
		    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	check(gate != MAP_FAILED, "BORE long shared");
	for (int id = 0; id < 4; id++) {
		children[id] = fork();
		if (children[id] < 0)
			goto out;
		if (!children[id]) {
			int rc;

			if (id == 0)
				rc = long_waiter(gate, cpus);
			else if (id == 1)
				rc = long_busy(gate);
			else
				rc = long_writer(gate, id - 2, cpus);
			if (rc)
				printf("BORE_LIVE_LONG_FAIL child=%d rc=%d errno=%d\n",
				       id, rc, errno);
			_exit(rc);
		}
	}
	stage = "park";
	limit = live_ns(CLOCK_MONOTONIC) + 4000000000ULL;
	while (!long_parked(children[0], cpus, LONG_GEN0)) {
		if (live_ns(CLOCK_MONOTONIC) >= limit)
			goto out;
		usleep(2000);
	}
	stage = "busy";
	if (!long_running(children[1], cpus, 0))
		goto out;
	for (round = 1; round <= LONG_ROUNDS; round++) {
		const struct long_window *w = gate->writer;
		unsigned int gen = LONG_GEN0 + round;

		stage = "writers";
		if (live_ns(CLOCK_MONOTONIC) >= end ||
		    !long_wait(&gate->ready, 2 * round) || !long_signal(&gate->launch) ||
		    !long_wait(&gate->finished, 2 * round) ||
		    w[0].round != round || w[1].round != round || !live_verify_ctl(cpus, gen))
			goto out;
		/* Intersection of user-space write windows only. This cannot
		 * establish simultaneous execution of kernel critical sections.
		 */
		if (w[0].begin < w[0].end && w[1].begin < w[1].end &&
		    w[0].begin < w[1].end && w[1].begin < w[0].end)
			overlaps++;
		stage = "waiter";
		if (!long_parked(children[0], cpus, gen))
			goto out;
		stage = "busy";
		if (!long_running(children[1], cpus, round))
			goto out;
	}
	stage = "wake";
	if (syscall(SYS_futex, &gate->park, FUTEX_WAKE, 1, NULL, NULL, 0) != 1)
		goto out;
	ok = 1;
	stage = "exit";
out:
	__atomic_store_n(&gate->quit, 1, __ATOMIC_RELEASE);
	for (int i = 0; i < 4; i++)
		if (children[i] > 0 && !live_reap(children[i], !ok))
			ok = 0;
	if (munmap(gate, sizeof(*gate)) || !ok || !live_verify_ctl(cpus, LONG_FINAL)) {
		printf("BORE_LIVE_LONG_FAIL stage=%s round=%d errno=%d\n", stage, round, errno);
		stop(0);
	}
	printf("BORE_LIVE_LONG_PASS transitions=%d writers=2 writes=%d "
	       "waiter_checks=%d busy_checks=%d overlaps=%d avail_before_kb=%llu "
	       "avail_after_kb=%llu generation=%d\n", LONG_ROUNDS, 2 * LONG_ROUNDS,
	       LONG_ROUNDS, LONG_ROUNDS, overlaps, before, long_available(), LONG_FINAL);
}

#endif
