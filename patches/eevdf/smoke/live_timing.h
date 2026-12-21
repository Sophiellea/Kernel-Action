/* SPDX-License-Identifier: GPL-2.0-only */
/* Isolated arm64 QEMU init. Include after live_switch.h. */
#ifndef SMOKE_LIVE_TIMING_H
#define SMOKE_LIVE_TIMING_H

struct live_timing_sync {
	int ready, done;
};

static int live_timing_busy(struct live_timing_sync *sync)
{
	cpu_set_t set;
	volatile unsigned long v = 1;

	alarm(45);
	CPU_ZERO(&set);
	CPU_SET(0, &set);
	if (sched_setaffinity(0, sizeof(set), &set) || sched_getcpu() != 0 ||
	    setpriority(PRIO_PROCESS, 0, 0) || sched_getscheduler(0) != SCHED_OTHER)
		return 111;
	for (int i = 0; i < 16384; i++)
		v = v * 1664525UL + 1013904223UL;
	__atomic_add_fetch(&sync->ready, 1, __ATOMIC_ACQ_REL);
	while (!__atomic_load_n(&sync->done, __ATOMIC_ACQUIRE))
		for (int i = 0; i < 16384; i++)
			v = v * 1664525UL + 1013904223UL;
	return sched_getcpu() == 0 ? 0 : 112;
}

/* Minimize the controller's CPU time when it shares CPU 0 with 64 workers.
 * Read just the leading fields of each proc file, outside the timed write.
 */
static int live_timing_read(pid_t pid, const char *name, char *buf, size_t size)
{
	char path[64];
	ssize_t n;
	int fd;

	snprintf(path, sizeof(path), "/proc/%d/%s", pid, name);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return 0;
	n = read(fd, buf, size - 1);
	close(fd);
	if (n <= 0)
		return 0;
	buf[n] = 0;
	return 1;
}

static int live_timing_running(pid_t pid, unsigned int gen)
{
	char buf[2048], *state, *epoch, *mode;
	unsigned int generation, enabled;

	if (!live_timing_read(pid, "stat", buf, sizeof(buf)))
		return 0;
	state = strrchr(buf, ')');
	if (!state || strncmp(state, ") R ", 4))
		return 0;
	if (!live_timing_read(pid, "sched", buf, sizeof(buf)))
		return 0;
	epoch = strstr(buf, "\nbore.generation");
	mode = strstr(buf, "\nbore.enabled");
	return epoch && mode &&
	       sscanf(epoch, "\nbore.generation : %u", &generation) == 1 &&
	       sscanf(mode, "\nbore.enabled : %u", &enabled) == 1 &&
	       generation == gen && enabled == 1U - (gen & 1);
}

struct live_timing_sample {
	unsigned long long wall_ns, thread_ns;
	long nvcsw, nivcsw;
};

static int live_timing_affinity(const cpu_set_t *mask)
{
	cpu_set_t actual;

	CPU_ZERO(&actual);
	return !sched_setaffinity(0, sizeof(*mask), mask) &&
	       !sched_getaffinity(0, sizeof(actual), &actual) &&
	       CPU_EQUAL(&actual, mask);
}

/* Nest the samples to keep the innermost wall interval comparable to
 * live_queue.h. Thread CPU time also brackets both wall clock reads.
 * Switch counts bracket both pairs of clock reads. None includes open,
 * close, the CPU checks or verification. These are not rq lock timings.
 */
static int live_timing_write(unsigned int gen, int writer, struct live_timing_sample *s)
{
	char value = (gen & 1) ? '0' : '1';
	unsigned long long cpu0, cpu1, wall0, wall1;
	struct rusage before, after;
	ssize_t n;
	int rc, current, fd = open(LIVE_CTL, O_WRONLY);

	if (fd < 0)
		return 0;
	if (sched_getcpu() != writer || getrusage(RUSAGE_THREAD, &before)) {
		close(fd);
		return 0;
	}
	cpu0 = live_ns(CLOCK_THREAD_CPUTIME_ID);
	wall0 = live_ns(CLOCK_MONOTONIC);
	n = write(fd, &value, 1);
	wall1 = live_ns(CLOCK_MONOTONIC);
	cpu1 = live_ns(CLOCK_THREAD_CPUTIME_ID);
	rc = getrusage(RUSAGE_THREAD, &after);
	current = sched_getcpu();
	if (close(fd) || n != 1 || rc || current != writer ||
	    !wall0 || wall1 <= wall0 || !cpu0 || cpu1 < cpu0 ||
	    before.ru_nvcsw < 0 || before.ru_nivcsw < 0 ||
	    after.ru_nvcsw < before.ru_nvcsw || after.ru_nivcsw < before.ru_nivcsw)
		return 0;
	s->wall_ns = wall1 - wall0;
	s->thread_ns = cpu1 - cpu0;
	s->nvcsw = after.ru_nvcsw - before.ru_nvcsw;
	s->nivcsw = after.ru_nivcsw - before.ru_nivcsw;
	return 1;
}

static int live_timing_group(int cpus, int n, int writer, unsigned int start,
			     const cpu_set_t *saved)
{
	const struct timespec window = { .tv_sec = 5, .tv_nsec = 200000000 };
	struct live_timing_sample samples[4] = {0};
	struct live_timing_sync *sync;
	unsigned long long limit;
	unsigned int gen = start;
	int ready = 0, count = 0, ok, restored;
	cpu_set_t mask;
	pid_t pids[64];

	/* Start each writer/load combination with a fresh printk window. */
	if (nanosleep(&window, NULL) || !live_verify_ctl(cpus, start))
		return 0;
	sync = mmap(NULL, sizeof(*sync), PROT_READ | PROT_WRITE,
		    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sync == MAP_FAILED)
		return 0;
	limit = live_ns(CLOCK_MONOTONIC) + 15000000000ULL;
	while (count < n) {
		pid_t child = fork();

		if (!child)
			_exit(live_timing_busy(sync));
		if (child < 0)
			break;
		pids[count++] = child;
	}
	while (count == n && (ready = __atomic_load_n(&sync->ready, __ATOMIC_ACQUIRE)) < n &&
	       live_ns(CLOCK_MONOTONIC) < limit)
		usleep(2000);
	CPU_ZERO(&mask);
	CPU_SET(writer, &mask);
	ok = ready == n && live_timing_affinity(&mask) && sched_getcpu() == writer;
	/* Check the entire level before the first write and after every write. */
	for (int step = 0; ok && step <= 4; step++) {
		if (step) {
			gen++;
			ok = live_timing_write(gen, writer, &samples[step - 1]) &&
			     live_verify_ctl(cpus, gen);
		}
		for (int i = 0; ok && i < n; i++) {
			ok = live_timing_running(pids[i], gen);
			if (!ok)
				printf("BORE_LIVE_TIMING_WORKER_FAIL gen=%u pid=%d\n",
				       gen, pids[i]);
		}
	}
	__atomic_store_n(&sync->done, 1, __ATOMIC_RELEASE);
	restored = live_timing_affinity(saved);
	for (int i = 0; i < count; i++)
		if (!live_reap(pids[i], 0))
			ok = 0;
	if (munmap(sync, sizeof(*sync)) || !restored || !ok) {
		printf("BORE_LIVE_TIMING_FAIL gen=%u workers=%d ready=%d spawned=%d "
		       "writer=%d affinity_restored=%d\n", gen, n, ready, count,
		       writer, restored);
		return 0;
	}
	for (unsigned int i = 0; i < 4; i++) {
		const struct live_timing_sample *s = &samples[i];
		unsigned int epoch = start + 1 + i;

		printf("BORE_LIVE_TIMING gen=%u enabled=%u workers=%d ready=%d "
		       "writer=%d wall_ns=%llu thread_ns=%llu nvcsw=%ld nivcsw=%ld\n",
		       epoch, 1U - (epoch & 1), n, ready, writer, s->wall_ns,
		       s->thread_ns, s->nvcsw, s->nivcsw);
	}
	return 1;
}

static void test_live_timing(int cpus)
{
	static const int levels[] = { 1, 16, 64 };
	unsigned int gen = 2, groups = 0;
	cpu_set_t saved;

	CPU_ZERO(&saved);
	check((cpus == 1 || cpus == 4) && live_verify_ctl(cpus, gen) &&
	      !sched_getaffinity(0, sizeof(saved), &saved) &&
	      CPU_ISSET(0, &saved) && CPU_ISSET(cpus - 1, &saved), "BORE timing entry");
	for (unsigned int i = 0; i < sizeof(levels)/sizeof(levels[0]); i++) {
		for (int writer = 0; writer < cpus; writer += 3) {
			check(live_timing_group(cpus, levels[i], writer, gen, &saved),
			      "BORE timing group");
			gen += 4;
			groups++;
		}
	}
	check(gen == (cpus == 1 ? 14U : 26U) && live_verify_ctl(cpus, gen),
	      "BORE timing final state");
	printf("BORE_LIVE_TIMING_PASS groups=%u transitions=%u generation=%u "
	       "affinity_restored=1\n", groups, gen - 2, gen);
}

#endif
