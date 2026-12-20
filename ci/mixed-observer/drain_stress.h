/* SPDX-License-Identifier: GPL-2.0-only */
/* Test-only PID 1 helper for the ACK QEMU smoke initramfs. */
#ifndef ACK_DRAIN_STRESS_H
#define ACK_DRAIN_STRESS_H
#include <linux/futex.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <time.h>

enum { DS_LANES = 3, DS_ROUNDS = 48, DS_SECONDS = 60 };
struct ds_lane {
	int ready, go, running;
	int source, target, moved;
};
struct ds_shared {
	struct ds_lane lane[DS_LANES];
	struct timespec end;
	int quit;
};

static int ds_expired(const struct timespec *end)
{
	struct timespec now;

	return clock_gettime(CLOCK_MONOTONIC, &now) ||
		now.tv_sec > end->tv_sec ||
		(now.tv_sec == end->tv_sec && now.tv_nsec >= end->tv_nsec);
}

static int ds_pin(pid_t pid, int cpu)
{
	cpu_set_t mask;

	CPU_ZERO(&mask);
	CPU_SET(cpu, &mask);
	return sched_setaffinity(pid, sizeof(mask), &mask);
}

static int ds_post(int *word, int val)
{
	__atomic_store_n(word, val, __ATOMIC_RELEASE);
	return (int)syscall(SYS_futex, word, FUTEX_WAKE, 1, NULL, NULL, 0);
}

/* Absolute monotonic timeout shared across all rounds. */
static int ds_wait(int *word, int val, const struct timespec *end)
{
	for (int i = 0; i < 32; i++) {
		int old = __atomic_load_n(word, __ATOMIC_ACQUIRE);

		if (old == val)
			return 0;
		if (old > val || ds_expired(end))
			return -1;
		if (syscall(SYS_futex, word, FUTEX_WAIT_BITSET, old, end, NULL,
			    FUTEX_BITSET_MATCH_ANY) < 0 && errno != EAGAIN && errno != EINTR)
			return -1;
	}
	return -1;
}

static int ds_worker(struct ds_shared *s, int i, int cpu)
{
	struct ds_lane *l = &s->lane[i];
	volatile unsigned long v = 1;

	if (prctl(PR_SET_NAME, "ds-worker", 0L, 0L, 0L) || ds_pin(0, cpu))
		return 20;
	if (i & 1) {
		int fd = open("/cg/test/cgroup.procs", O_WRONLY);

		if (fd < 0 || write(fd, "0", 1) != 1)
			return 21;
		close(fd);
	}
	for (int r = 1; r <= DS_ROUNDS; r++) {
		/* Consume part of a slice with another fair task queued locally. */
		for (int j = 0; j < 125000 + 55000 * ((r + i) % 4); j++)
			v = v * 1664525UL + 1013904223UL;
		if (ds_post(&l->ready, r) < 0 || ds_wait(&l->go, r, &s->end))
			return 22;
		if (sched_getcpu() != l->source || l->source == l->target)
			return 23;
		/* Stay runnable until a remote one-CPU mask forces us off source. */
		if (ds_post(&l->running, r) < 0)
			return 24;
		for (int k = 0; k < 20000000; k++) {
			if (sched_getcpu() == l->target) {
				__atomic_store_n(&l->moved, r, __ATOMIC_RELEASE);
				break;
			}
			if (!(k & 1023) && ds_expired(&s->end))
				return 25;
		}
		if (__atomic_load_n(&l->moved, __ATOMIC_ACQUIRE) != r)
			return 26;
	}
	return 0;
}

/* A pinned competitor keeps the CPU busy while its peer blocks. */
static int ds_load(struct ds_shared *s, int cpu)
{
	volatile unsigned long v = 1;

	if (prctl(PR_SET_NAME, "ds-load", 0L, 0L, 0L) || ds_pin(0, cpu))
		return 30;
	for (;;) {
		if (__atomic_load_n(&s->quit, __ATOMIC_ACQUIRE))
			return 0;
		if (ds_expired(&s->end))
			return 31;
		for (int k = 0; k < 4096; k++)
			v = v * 1664525UL + 1013904223UL;
	}
}

static int ds_sample(pid_t pid)
{
	char path[64], buf[32768], *flag;
	int fd, value = 0;
	ssize_t len;

	snprintf(path, sizeof(path), "/proc/%d/sched", pid);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	len = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (len <= 0)
		return -1;
	buf[len] = 0;
	flag = strstr(buf, "eevdf.delayed");
	if (!flag || sscanf(flag, "eevdf.delayed : %d", &value) != 1 ||
	    (value != 0 && value != 1))
		return -1;
	return value;
}

static int exercise_drain_stress(int n)
{
	/* Keep PID 1 on CPU 0. CPU 1..3 each have one persistent competitor. */
	const int count = DS_LANES, base = 1;
	struct ds_shared *s;
	cpu_set_t saved;
	const int expected = count * DS_ROUNDS;
	int cpu[DS_LANES] = {0}, errors = 0, rounds = 0, moved = 0;
	int changes = 0, wakes = 0, early = 0, samples = 0, left = 0;
	pid_t pid[2 * DS_LANES] = {0};

	if (n != count + base || sched_getaffinity(0, sizeof(saved), &saved)) {
		puts("DRAIN_STRESS_ERRORS=1");
		return 0;
	}
	s = mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE,
		 MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (s == MAP_FAILED) {
		puts("DRAIN_STRESS_ERRORS=1");
		return 0;
	}
	if (clock_gettime(CLOCK_MONOTONIC, &s->end) || ds_pin(0, 0))
		goto fail;
	s->end.tv_sec += DS_SECONDS;
	for (int i = 0; i < 2 * count; i++) {
		int lane = i % count;

		cpu[lane] = base + lane;
		pid[i] = fork();
		if (pid[i] < 0)
			goto fail;
		if (!pid[i])
			_exit(i < count ? ds_load(s, cpu[lane]) :
			      ds_worker(s, lane, cpu[lane]));
		left++;
	}
	for (int r = 1; r <= DS_ROUNDS; r++) {
		for (int i = 0; i < count; i++) {
			struct ds_lane *l = &s->lane[i];
			pid_t p = pid[count + i];
			int phase = (r + i) % 3;
			int rc;

			if (ds_expired(&s->end) || ds_wait(&l->ready, r, &s->end))
				goto fail;
			if (phase == 0) {
				/* These count requests. Kernel probes count actual interleavings. */
				early++;
			} else if (phase == 1) {
				cpu[i] = base + (cpu[i] - base + 1) % count;
				if (ds_pin(p, cpu[i]))
					goto fail;
				changes++;
			} else {
				rc = ds_sample(p);
				if (rc < 0 || setpriority(PRIO_PROCESS, p, r / 8))
					goto fail;
				samples += rc;
			}
			l->source = cpu[i];
			l->target = base + (cpu[i] - base + 1) % count;
			rc = ds_post(&l->go, r);
			if (rc < 0 || ds_wait(&l->running, r, &s->end))
				goto fail;
			wakes += rc;
			if (ds_pin(p, l->target))
				goto fail;
			cpu[i] = l->target;
			rounds++;
		}
	}
	goto finish;
fail:
	printf("DRAIN_STRESS_FAILED_AT=%d ERRNO=%d\n", rounds, errno);
	errors++;
finish:
	__atomic_store_n(&s->quit, 1, __ATOMIC_RELEASE);
	/* Reap only our own children. Never wait indefinitely for a stuck guest. */
	for (int pass = 0; left && pass < 2; pass++) {
		if (pass || errors)
			for (int i = 0; i < 2 * count; i++)
				if (pid[i] > 0)
					kill(pid[i], SIGKILL);
		for (int poll = 0; left && poll < 1000; poll++) {
			for (int i = 0; i < 2 * count; i++) {
				int status;

				if (pid[i] <= 0 || waitpid(pid[i], &status, WNOHANG) != pid[i])
					continue;
				if (!WIFEXITED(status) || WEXITSTATUS(status)) {
					printf("DRAIN_STRESS_CHILD=%d STATUS=%d\n", i, status);
					errors++;
				}
				pid[i] = 0;
				left--;
			}
			if (left)
				usleep(1000);
		}
	}
	for (int i = 0; i < count; i++)
		moved += __atomic_load_n(&s->lane[i].moved, __ATOMIC_ACQUIRE);
	if (sched_setaffinity(0, sizeof(saved), &saved))
		errors++;
	if (left || moved != expected || rounds != moved || !wakes ||
	    changes != expected / 3 || early != expected / 3)
		errors++;
	printf("DRAIN_STRESS_EXPECTED=%d\nDRAIN_STRESS_MOVED=%d\n", expected, moved);
	printf("DRAIN_STRESS_SLEEP_MASKS=%d\nDRAIN_STRESS_FAST_WAKE_REQUESTS=%d\n", changes, early);
	printf("DRAIN_STRESS_FUTEX_WAKES=%d\nDRAIN_STRESS_DELAY_SAMPLES=%d\n", wakes, samples);
	printf("DRAIN_STRESS_ERRORS=%d\n", errors);
	munmap(s, sizeof(*s));
	if (!errors)
		puts("DRAIN_STRESS_PASS");
	return !errors;
}
#endif
