/* SPDX-License-Identifier: GPL-2.0-only */
/* Isolated arm64 QEMU init. Include after live_switch.h. */
#ifndef SMOKE_LIVE_QUEUE_H
#define SMOKE_LIVE_QUEUE_H

struct live_queue_sync {
	int ready, done;
};

static int live_queue_busy(struct live_queue_sync *sync)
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
static int live_queue_read(pid_t pid, const char *name, char *buf, size_t size)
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

static int live_queue_running(pid_t pid, unsigned int gen)
{
	char buf[2048], *state, *epoch, *mode;
	unsigned int generation, enabled;

	if (!live_queue_read(pid, "stat", buf, sizeof(buf)))
		return 0;
	state = strrchr(buf, ')');
	if (!state || strncmp(state, ") R ", 4))
		return 0;
	if (!live_queue_read(pid, "sched", buf, sizeof(buf)))
		return 0;
	epoch = strstr(buf, "\nbore.generation");
	mode = strstr(buf, "\nbore.enabled");
	return epoch && mode &&
	       sscanf(epoch, "\nbore.generation : %u", &generation) == 1 &&
	       sscanf(mode, "\nbore.enabled : %u", &enabled) == 1 &&
	       generation == gen && enabled == 1U - (gen & 1);
}

/* End-to-end write(2) elapsed time includes scheduling and kernel logging.
 * It does not measure the time spent under any one runqueue lock.
 */
static unsigned long long live_queue_write(unsigned int gen)
{
	char value = (gen & 1) ? '0' : '1';
	unsigned long long start, end;
	ssize_t n;
	int fd = open(LIVE_CTL, O_WRONLY);

	if (fd < 0)
		return 0;
	start = live_ns(CLOCK_MONOTONIC);
	n = write(fd, &value, 1);
	end = live_ns(CLOCK_MONOTONIC);
	if (close(fd) || n != 1 || !start || end <= start)
		return 0;
	return end - start;
}

static void test_live_queue(int cpus)
{
	static const int levels[] = { 1, 16, 64 };
	const struct timespec window = { .tv_sec = 5, .tv_nsec = 200000000 };
	unsigned int gen = 18;

	check(live_verify_ctl(cpus, gen), "BORE queue entry");
	for (unsigned int level = 0; level < sizeof(levels)/sizeof(levels[0]); level++) {
		int n = levels[level], ready = 0, count = 0, ok;
		unsigned long long limit, elapsed[4] = {0};
		struct live_queue_sync *sync;
		pid_t pids[64];

		/* Prior groups and levels can exhaust the kernel printk ratelimit. */
		check(!nanosleep(&window, NULL), "BORE queue logging window");
		sync = mmap(NULL, sizeof(*sync), PROT_READ | PROT_WRITE,
			    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
		check(sync != MAP_FAILED, "BORE queue shared");
		limit = live_ns(CLOCK_MONOTONIC) + 15000000000ULL;
		while (count < n) {
			pid_t child = fork();

			if (!child)
				_exit(live_queue_busy(sync));
			if (child < 0)
				break;
			pids[count++] = child;
		}
		while (count == n && (ready = __atomic_load_n(&sync->ready, __ATOMIC_ACQUIRE)) < n &&
		       live_ns(CLOCK_MONOTONIC) < limit)
			usleep(2000);
		ok = ready == n;
		/* Verify all workers at entry and on both sides of each transition. */
		for (int step = 0; ok && step <= 4; step++) {
			if (step) {
				elapsed[step - 1] = live_queue_write(++gen);
				ok = elapsed[step - 1] && live_verify_ctl(cpus, gen);
			}
			for (int i = 0; ok && i < n; i++) {
				ok = live_queue_running(pids[i], gen);
				if (!ok)
					printf("BORE_LIVE_QUEUE_WORKER_FAIL gen=%u pid=%d\n",
					       gen, pids[i]);
			}
		}
		__atomic_store_n(&sync->done, 1, __ATOMIC_RELEASE);
		for (int i = 0; i < count; i++)
			if (!live_reap(pids[i], 0))
				ok = 0;
		check(!munmap(sync, sizeof(*sync)), "BORE queue munmap");
		if (!ok) {
			printf("BORE_LIVE_QUEUE_FAIL gen=%u workers=%d ready=%d spawned=%d\n",
			       gen, n, ready, count);
			stop(0);
		}
		for (unsigned int i = 0; i < 4; i++) {
			unsigned int epoch = gen - 3 + i;

			printf("BORE_LIVE_QUEUE gen=%u enabled=%u cpu=0 workers=%d ready=%d "
			       "write_ns=%llu\n", epoch, 1U - (epoch & 1), n, ready, elapsed[i]);
		}
	}
	check(gen == 30 && live_verify_ctl(cpus, 30), "BORE queue final state");
	puts("BORE_LIVE_QUEUE_PASS levels=3 transitions=12 generation=30");
}

#endif
