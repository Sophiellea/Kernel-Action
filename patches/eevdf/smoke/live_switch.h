/* SPDX-License-Identifier: GPL-2.0-only */
/* Include after check() and stop() in the isolated arm64 QEMU init. */
#ifndef SMOKE_LIVE_SWITCH_H
#define SMOKE_LIVE_SWITCH_H

#include <linux/futex.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>

#define LIVE_CTL "/proc/sys/kernel/sched_bore"

struct live_sched {
	unsigned long long generation, base, burst, weight;
	unsigned int enabled, delay, q8, score, waiting;
	int prio, policy;
};

struct live_shared {
	int word, done;
};

static int live_read(pid_t pid, struct live_sched *s)
{
	char path[64], line[256], version[32] = "";
	unsigned int mask = 0;
	FILE *f;

	snprintf(path, sizeof(path), "/proc/%d/sched", pid);
	f = fopen(path, "r");
	if (!f)
		return 0;
	*s = (struct live_sched){0};
#define LIVE_FIELD(name, fmt, dst, bit) \
	if (sscanf(line, name " : " fmt, dst) == 1) { mask |= 1U << bit; continue; }
	while (fgets(line, sizeof(line), f)) {
		LIVE_FIELD("bore.version", "%31s", version, 0)
		LIVE_FIELD("bore.enabled", "%u", &s->enabled, 1)
		LIVE_FIELD("bore.generation", "%llu", &s->generation, 2)
		LIVE_FIELD("eevdf.base_slice_ns", "%llu", &s->base, 3)
		LIVE_FIELD("eevdf.delay_dequeue", "%u", &s->delay, 4)
		LIVE_FIELD("bore.burst_time", "%llu", &s->burst, 5)
		LIVE_FIELD("bore.penalty", "%u", &s->q8, 6)
		LIVE_FIELD("bore.score", "%u", &s->score, 7)
		LIVE_FIELD("se.load.weight", "%llu", &s->weight, 8)
		LIVE_FIELD("bore.futex_waiting", "%u", &s->waiting, 9)
		LIVE_FIELD("prio", "%d", &s->prio, 10)
		LIVE_FIELD("policy", "%d", &s->policy, 11)
	}
#undef LIVE_FIELD
	if (ferror(f))
		mask = 0;
	fclose(f);
	return mask == 4095 && !strcmp(version, "7.0.3") && s->delay == 1 &&
	       s->q8 <= 10239 && s->score == (s->q8 >> 8) && s->waiting <= 1;
}

static int live_mode(const struct live_sched *s, int cpus, unsigned int gen)
{
	unsigned int factor = 1, on = !(gen & 1);

	for (int n = cpus < 8 ? cpus : 8; n > 1; n >>= 1)
		factor++;
	return s->generation == gen && s->enabled == on &&
	       s->base == (on ? 4000000ULL : 700000ULL * factor);
}

static int live_verify_ctl(int cpus, unsigned int gen)
{
	struct live_sched s = {0};
	struct stat st;
	char buf[8];
	int fd = open(LIVE_CTL, O_RDONLY);
	int ok;

	if (fd < 0)
		return 0;
	ok = !fstat(fd, &st) && (st.st_mode & 0777) == 0644 &&
	     read(fd, buf, sizeof(buf)) == 2 && buf[0] == ('1' - (int)(gen & 1)) &&
	     buf[1] == '\n';
	close(fd);
	if (!ok || !live_read(getpid(), &s) || !live_mode(&s, cpus, gen)) {
		printf("BORE_LIVE_CTL_FAIL expected_gen=%u sysctl_ok=%d "
		       "enabled=%u gen=%llu base_ns=%llu\n",
		       gen, ok, s.enabled, s.generation, s.base);
		errno = EPROTO;
		return 0;
	}
	return 1;
}

/* Never reuse a sysctl file offset, including for a repeated value. */
static int live_write(const char *value, int reject, int cpus, unsigned int gen)
{
	size_t len = strlen(value);
	int fd = open(LIVE_CTL, O_WRONLY);
	ssize_t rc;
	int err;

	if (fd < 0)
		return 0;
	rc = write(fd, value, len);
	err = errno;
	close(fd);
	if (reject ? (rc != -1 || (err != EINVAL && err != ERANGE)) :
		     rc != (ssize_t)len) {
		printf("BORE_LIVE_WRITE_FAIL gen=%u reject=%d rc=%zd errno=%d\n",
		       gen, reject, rc, rc < 0 ? err : 0);
		return 0;
	}
	return live_verify_ctl(cpus, gen);
}

static int live_waiter(struct live_shared *shared, int cpus)
{
	struct timespec timeout = { .tv_sec = 70 };
	struct live_sched s;

	alarm(75);
	if (setpriority(PRIO_PROCESS, 0, 0))
		return 61;
	if (syscall(SYS_futex, &shared->word, FUTEX_WAIT, 0, &timeout, NULL, 0))
		return 62;
	if (!live_read(getpid(), &s) || !live_mode(&s, cpus, 2) || s.waiting)
		return 63;
	return 0;
}

static int live_spinner(struct live_shared *shared)
{
	volatile unsigned long v = 1;

	alarm(75);
	if (setpriority(PRIO_PROCESS, 0, 0))
		return 64;
	while (!__atomic_load_n(&shared->done, __ATOMIC_ACQUIRE))
		for (int i = 0; i < 16384; i++)
			v = v * 1664525UL + 1013904223UL;
	return 0;
}

static int live_weight(const struct live_sched *s)
{
	static const unsigned int weights[] = {
		1024, 820, 655, 526, 423, 335, 272, 215, 172, 137,
		110, 87, 70, 56, 45, 36, 29, 23, 18, 15
	};

	return s->policy == SCHED_OTHER && s->prio == 120 &&
	       s->weight == (weights[s->score < 19 ? s->score : 19] << 10);
}

static unsigned long long live_ns(clockid_t id)
{
	struct timespec t;

	if (clock_gettime(id, &t))
		return 0;
	return (unsigned long long)t.tv_sec * 1000000000ULL + t.tv_nsec;
}

static int live_sample(pid_t busy, pid_t waiter, int cpus, unsigned int gen)
{
	struct live_sched a = {0}, b = {0};
	clockid_t id;
	unsigned long long start, elapsed = 0;
	unsigned long long limit = live_ns(CLOCK_MONOTONIC) + 15000000000ULL;

	int err = clock_getcpuclockid(busy, &id);

	if (err) {
		printf("BORE_LIVE_CLOCK_FAIL gen=%u errno=%d\n", gen, err);
		return 0;
	}
	start = live_ns(id);
	/* At OFF, check the busy task immediately as well as after it runs. */
	if (gen == 1 && (!live_read(busy, &a) || !live_mode(&a, cpus, gen) ||
			 a.burst || a.q8 || a.waiting || !live_weight(&a)))
		goto failed;
	for (int i = 0; i < 5000 && live_ns(CLOCK_MONOTONIC) < limit; i++) {
		unsigned long long now = live_ns(id);

		if (now < start)
			goto failed;
		elapsed = now - start;
		if (elapsed >= 64000000ULL) {
			if (!live_read(busy, &a) || !live_read(waiter, &b) ||
			    !live_mode(&a, cpus, gen) || !live_mode(&b, cpus, gen) ||
			    a.waiting || (gen && !b.waiting))
				goto failed;
			if (gen && (b.burst || b.q8))
				goto failed;
			if (!a.enabled && (a.burst || a.q8))
				goto failed;
			/* A tick can interleave the lockless score and weight reads. */
			if (b.waiting && live_weight(&a) && live_weight(&b) &&
			    (!a.enabled || (a.burst >= (1ULL << 25) && a.score >= 3))) {
				printf("BORE_LIVE gen=%u enabled=%u base_ns=%llu cpu_ns=%llu "
				       "burst_ns=%llu penalty_q8=%u score=%u weight=%llu "
				       "waiting=%u waiter_weight=%llu\n",
				       gen, a.enabled, a.base, elapsed, a.burst, a.q8,
				       a.score, a.weight, b.waiting, b.weight);
				return 1;
			}
		}
		usleep(2000);
	}
failed:
	printf("BORE_LIVE_SAMPLE_FAIL gen=%u elapsed=%llu busy=%llu/%u/%llu/%u/%llu "
	       "waiter=%llu/%u/%llu/%u/%llu waiting=%u\n", gen, elapsed,
	       a.generation, a.enabled, a.burst, a.q8, a.weight,
	       b.generation, b.enabled, b.burst, b.q8, b.weight, b.waiting);
	return 0;
}

static int live_reap(pid_t pid, int abort_test)
{
	int status;

	if (pid <= 0)
		return 0;
	if (abort_test)
		kill(pid, SIGKILL);
	for (int i = 0; i < 5000; i++) {
		pid_t done = waitpid(pid, &status, WNOHANG);

		if (done == pid) {
			if (!abort_test && WIFEXITED(status) && !WEXITSTATUS(status))
				return 1;
			printf("BORE_LIVE_CHILD_FAIL pid=%d status=%d\n", pid, status);
			return 0;
		}
		if (done < 0 && errno != EINTR)
			break;
		if (i == 3999) {
			abort_test = 1;
			kill(pid, SIGKILL);
		}
		usleep(2000);
	}
	printf("BORE_LIVE_REAP_FAIL pid=%d\n", pid);
	return 0;
}

static void test_live_switch(int cpus)
{
	static const char * const bad[] = { "2", "-1", "x", "0x", "0\n1", " 0", "+0" };
	struct live_shared *shared;
	pid_t busy, waiter;
	int ok, reaped_busy, reaped_waiter;

	check(live_verify_ctl(cpus, 0), "BORE live initial state");
	for (size_t i = 0; i < sizeof(bad)/sizeof(bad[0]); i++) {
		if (!live_write(bad[i], 1, cpus, 0)) {
			printf("BORE_LIVE_INVALID_FAIL case=%zu\n", i);
			stop(0);
		}
	}
	check(live_write("1", 0, cpus, 0), "BORE live repeat ON");
	puts("BORE_LIVE_INPUTS_PASS rejected=7 mode=0644");
	shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE,
		      MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	check(shared != MAP_FAILED, "BORE live shared");
	waiter = fork();
	check(waiter >= 0, "BORE live waiter");
	if (!waiter)
		_exit(live_waiter(shared, cpus));
	busy = fork();
	if (!busy)
		_exit(live_spinner(shared));
	ok = busy > 0 && live_sample(busy, waiter, cpus, 0) &&
	     live_write("0\n", 0, cpus, 1) && live_sample(busy, waiter, cpus, 1) &&
	     live_write("0", 0, cpus, 1) && live_write("1", 0, cpus, 2) &&
	     live_sample(busy, waiter, cpus, 2) && live_write("1\n", 0, cpus, 2);
	__atomic_store_n(&shared->done, 1, __ATOMIC_RELEASE);
	if (ok)
		ok = syscall(SYS_futex, &shared->word, FUTEX_WAKE, 1, NULL, NULL, 0) == 1;
	reaped_busy = live_reap(busy, !ok);
	reaped_waiter = live_reap(waiter, !ok);
	check(!munmap(shared, sizeof(*shared)), "BORE live munmap");
	check(ok && reaped_busy && reaped_waiter, "BORE live transition");
	puts("BORE_LIVE_SWITCH_PASS transitions=2 repeats=3 waiter_cleared=1");
}

#endif
