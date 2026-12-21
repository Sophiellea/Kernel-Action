/* SPDX-License-Identifier: GPL-2.0-only */
/* Four-vCPU QEMU init only. Include after the BORE and init helpers. */
#ifndef SMOKE_LIVE_HOTPLUG_H
#define SMOKE_LIVE_HOTPLUG_H

#include <signal.h>

#define HP_CPU3 "/sys/devices/system/cpu/cpu3/online"
#define HP_ONLINE "/sys/devices/system/cpu/online"
#define HP_BORE "/proc/sys/kernel/sched_bore"

struct hp_step {
	unsigned int online, gen, enabled;
};

static int hp_text(const char *path, const char *expected)
{
	char buf[32];
	ssize_t n;
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		return 0;
	n = read(fd, buf, sizeof(buf));
	close(fd);
	return n == (ssize_t)strlen(expected) && !memcmp(buf, expected, (size_t)n);
}

static int hp_online(unsigned int online)
{
	return hp_text(HP_CPU3, online == 4 ? "1\n" : "0\n") &&
	       hp_text(HP_ONLINE, online == 4 ? "0-3\n" : "0-2\n");
}

/* Keep potentially slow writes and affinity probes out of PID 1. The host
 * QEMU timeout also bounds a guest that stops scheduling altogether.
 */
static int hp_wait(pid_t child)
{
	int status;

	if (child <= 0)
		return 0;
	for (int i = 0; i < 5100; i++) {
		pid_t done = waitpid(child, &status, WNOHANG);

		if (done == child) {
			if (i < 5000 && WIFEXITED(status) && !WEXITSTATUS(status))
				return 1;
			printf("BORE_HOTPLUG_CHILD_FAIL status=%d\n", status);
			return 0;
		}
		if (done < 0 && errno != EINTR)
			return 0;
		if (i == 4999)
			kill(child, SIGKILL);
		usleep(2000);
	}
	return 0;
}

static int hp_write(const char *path, int on)
{
	pid_t child = fork();

	if (!child) {
		int fd;
		char value = on ? '1' : '0';

		alarm(8);
		fd = open(path, O_WRONLY);
		if (fd < 0 || write(fd, &value, 1) != 1 || close(fd)) {
			printf("BORE_HOTPLUG_WRITE_FAIL path=%s value=%c errno=%d\n",
			       path, value, errno);
			_exit(121);
		}
		_exit(0);
	}
	return hp_wait(child);
}

/* Read the actual slice. Strict live_mode() assumes hotplug already
 * recomputed LOG scaling, which is what this experiment is measuring.
 */
static int hp_slice(const struct hp_step *step, unsigned long long *base)
{
	char line[256];
	unsigned int enabled = 2, switching = 0, delay = 0;
	unsigned long long generation = ~0ULL;
	FILE *fp = fopen("/proc/self/sched", "r");

	if (!fp)
		return 0;
	*base = 0;
#ifdef TEST_BORE_LIVE
	switching = 1;
#endif
	while (fgets(line, sizeof(line), fp)) {
		if (sscanf(line, "bore.enabled : %u", &enabled) == 1 ||
		    sscanf(line, "bore.generation : %llu", &generation) == 1 ||
		    sscanf(line, "bore.switching : %u", &switching) == 1 ||
		    sscanf(line, "eevdf.delay_dequeue : %u", &delay) == 1 ||
		    sscanf(line, "eevdf.base_slice_ns : %llu", base) == 1)
			continue;
	}
	if (ferror(fp))
		*base = 0;
	fclose(fp);
	return generation == step->gen && enabled == step->enabled && !switching &&
	       delay == 1 && (enabled ? *base == 4000000ULL :
			      (*base == 1400000ULL || *base == 2100000ULL));
}

static int hp_probe(const struct hp_step *step, unsigned long long base)
{
	volatile unsigned long v = 1;
	unsigned long long observed;
	long long start;
	cpu_set_t set;
	int rc;

	alarm(8);
	CPU_ZERO(&set);
	CPU_SET(3, &set);
	rc = sched_setaffinity(0, sizeof(set), &set);
	if (step->online == 3) {
		if (rc != -1 || errno != EINVAL)
			return 122;
	} else if (rc || sched_getcpu() != 3) {
		return 123;
	}
	if (setpriority(PRIO_PROCESS, 0, 0) || sched_getscheduler(0) != SCHED_OTHER ||
	    !hp_slice(step, &observed) || observed != base)
		return 124;
	start = cpu_ns();
	do {
		for (int i = 0; i < 65536; i++)
			v = v * 1664525UL + 1013904223UL;
	} while (cpu_ns() - start < 64000000LL);
	rc = sched_getcpu();
	if (rc < 0 || (step->online == 4 ? rc != 3 : rc >= 3))
		return 125;
	for (int i = 0; i < 8; i++) {
#ifdef TEST_BORE_LIVE
		struct live_sched s;

		if (!live_read(getpid(), &s) || s.generation != step->gen ||
		    s.enabled != step->enabled || s.base != base || s.waiting)
			return 126;
		if (live_weight(&s) && (s.enabled ?
		    (s.burst >= (1ULL << 25) && s.score >= 3) : (!s.burst && !s.q8)))
			return 0;
#else
		struct bore_sample s;

		if (!read_bore("/proc/self/sched", &s) || s.base_slice != base || s.waiting)
			return 126;
		if (!s.burst && !s.penalty && !s.score && s.weight == (1024U << 10))
			return 0;
#endif
	}
	return 127;
}

static unsigned int hp_expected(const struct hp_step *step)
{
	return step->enabled ? 4000000U : (step->online == 4 ? 2100000U : 1400000U);
}

static void test_hotplug(int cpus)
{
#ifdef TEST_BORE_LIVE
	static const struct hp_step steps[] = {
		{4, 2, 1}, {4, 3, 0}, {3, 3, 0}, {4, 3, 0}, {3, 3, 0},
		{3, 4, 1}, {3, 5, 0}, {3, 6, 1}, {4, 6, 1}, {3, 6, 1}, {4, 6, 1}
	};
	const mode_t mode = 0644;
#elif defined(TEST_BORE_OFF)
	static const struct hp_step steps[] = { {4, 0, 0}, {3, 0, 0}, {4, 0, 0} };
	const mode_t mode = 0444;
#else
#error "hotplug requires TEST_BORE_LIVE or TEST_BORE_OFF"
#endif
	enum { count = sizeof(steps)/sizeof(steps[0]) };
	unsigned int mismatches = 0;
	struct stat st;
	int fd = open(HP_CPU3, O_WRONLY);

	if (fd < 0 || close(fd) || cpus != 4 || !hp_online(4) ||
	    stat(HP_BORE, &st) || (st.st_mode & 0777) != mode) {
		printf("BORE_HOTPLUG_UNAVAILABLE cpus=%d errno=%d\n", cpus, errno);
		stop(0);
	}
	for (unsigned int i = 0; i < count; i++) {
		const struct hp_step *step = &steps[i];
		unsigned int expected = hp_expected(step);
		unsigned long long base = 0;
		int ok = 1;

		if (i && step->online != steps[i - 1].online)
			ok = hp_write(HP_CPU3, step->online == 4);
#ifdef TEST_BORE_LIVE
		if (i && step->gen != steps[i - 1].gen)
			ok = ok && hp_write(HP_BORE, step->enabled);
#endif
		ok = ok && hp_online(step->online) &&
		     hp_text(HP_BORE, step->enabled ? "1\n" : "0\n") && hp_slice(step, &base);
		if (ok) {
			pid_t child = fork();

			if (!child)
				_exit(hp_probe(step, base));
			ok = hp_wait(child) && hp_online(step->online);
		}
		if (!ok) {
			printf("BORE_HOTPLUG_STEP_FAIL step=%u online=%u gen=%u base_ns=%llu\n",
			       i, step->online, step->gen, base);
			if (!hp_online(4))
				hp_write(HP_CPU3, 1);
#ifdef TEST_BORE_LIVE
			if (!hp_text(HP_BORE, "1\n"))
				hp_write(HP_BORE, 1);
#endif
			printf("BORE_HOTPLUG_RESTORE online_ok=%d mode_ok=%d\n",
			       hp_online(4), hp_text(HP_BORE, steps[0].enabled ? "1\n" : "0\n"));
			stop(0);
		}
		mismatches += base != expected;
		printf("BORE_HOTPLUG step=%u online=%u gen=%u enabled=%u base_ns=%llu "
		       "expected_ns=%u cpu3_run=%d\n", i, step->online, step->gen,
		       step->enabled, base, expected, step->online == 4);
	}
	printf("BORE_HOTPLUG_PASS steps=%u transitions=%u generation=%u slice_mismatches=%u\n",
	       (unsigned int)count, steps[count - 1].gen - steps[0].gen,
	       steps[count - 1].gen, mismatches);
}

#endif
