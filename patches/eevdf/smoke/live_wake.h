/* SPDX-License-Identifier: GPL-2.0-only */
/* QEMU init only. Include after read_bore() and cpu_ns(). */
#ifndef SMOKE_LIVE_WAKE_H
#define SMOKE_LIVE_WAKE_H

#include <poll.h>
#include <signal.h>

enum { WAKE_SAMPLE_ROUNDS = 3 };

struct wake_sample_row {
	struct bore_sample busy, sleeping, first, later;
	unsigned long long busy_cpu, blocked, baseline, first_end, later_end;
};

static unsigned long long wake_sample_wall(void)
{
	struct timespec t;

	if (clock_gettime(CLOCK_MONOTONIC, &t))
		return 0;
	return (unsigned long long)t.tv_sec * 1000000000ULL + t.tv_nsec;
}

/* The ACK Q8 rule uses the bit length and the eight bits immediately
 * below the highest set bit. A prior, smoothed penalty can still dominate.
 */
static unsigned int wake_sample_raw(unsigned long long ns)
{
	unsigned int bits, fraction, q8;

	if (ns < (1ULL << 23))
		return 0;
	bits = 64 - __builtin_clzll(ns);
	fraction = (ns >> (bits - 9)) & 255U;
	q8 = ((bits - 24) * 256 + fraction) * 3 / 2;
	return q8 < 10239 ? q8 : 10239;
}

static int wake_sample_weight(const struct bore_sample *s)
{
	static const unsigned int weights[] = {
		1024, 820, 655, 526, 423, 335, 272, 215, 172, 137,
		110, 87, 70, 56, 45, 36, 29, 23, 18, 15
	};

	return !s->waiting && s->score == (s->penalty >> 8) &&
	       s->weight == (weights[s->score < 19 ? s->score : 19] << 10);
}

static int wake_sample_check(const struct bore_sample *s, unsigned int prev)
{
	unsigned int current = wake_sample_raw(s->burst);

	return wake_sample_weight(s) && s->penalty == (current > prev ? current : prev);
}

static unsigned long long wake_sample_spin(unsigned long long start, unsigned long long goal)
{
	volatile unsigned long v = 1;
	unsigned long long now;

	do {
		for (int i = 0; i < 8192; i++)
			v = v * 1664525UL + 1013904223UL;
		now = cpu_ns();
	} while (now - start < goal);
	return now - start;
}

static int wake_sample_child(int cpus, int ready, int resume, struct wake_sample_row *rows)
{
	cpu_set_t mask;

	alarm(25);
	CPU_ZERO(&mask);
	CPU_SET(cpus - 1, &mask);
	if (sched_setaffinity(0, sizeof(mask), &mask) || sched_getcpu() != cpus - 1 ||
	    sched_getscheduler(0) != SCHED_OTHER || setpriority(PRIO_PROCESS, 0, 0) ||
	    getpriority(PRIO_PROCESS, 0) != 0)
		return 181;
	/* Clear inherited history once, before any measured round. */
	if (sched_yield() || sched_yield())
		return 182;
	for (int i = 0; i < WAKE_SAMPLE_ROUNDS; i++) {
		struct wake_sample_row *r = rows + i;
		char token = '1' + i, reply;
		int valid = 0;

		r->busy_cpu = wake_sample_spin(cpu_ns(), 64000000ULL);
		for (int pass = 0; pass < 8; pass++) {
			if (!read_bore("/proc/self/sched", &r->busy))
				return 183;
			/* A tick may separate the lockless score and weight reads. */
			if (r->busy.burst >= (1ULL << 25) && wake_sample_weight(&r->busy) &&
			    r->busy.penalty >= wake_sample_raw(r->busy.burst)) {
				valid = 1;
				break;
			}
		}
		if (!valid)
			return 184;
		if (write(ready, &token, 1) != 1 || read(resume, &reply, 1) != 1 || reply != token)
			return 185;
		/* First observation before any explicit clock read, logging or
		 * affinity check. The syscall itself can be preempted or ticked.
		 */
		if (!read_bore("/proc/self/sched", &r->first))
			return 186;
		r->first_end = cpu_ns();
		/* This deliberately advances task_sched_runtime() on current. */
		wake_sample_spin(r->first_end, 5000000ULL);
		if (!read_bore("/proc/self/sched", &r->later))
			return 187;
		r->later_end = cpu_ns();
	}
	return 0;
}

struct wake_sample_idle {
	unsigned long long runtime, switches;
};

/* se.sum_exec_runtime is printed as milliseconds with six fractional
 * digits, so it preserves the scheduler's integer nanoseconds.
 */
static int wake_sample_snapshot(pid_t pid, const char *path, struct wake_sample_idle *s)
{
	char statpath[64], line[256], *state;
	unsigned int delayed = 1;
	FILE *fp;
	int ok;

	snprintf(statpath, sizeof(statpath), "/proc/%d/stat", pid);
	fp = fopen(statpath, "r");
	if (!fp)
		return 0;
	state = fgets(line, sizeof(line), fp) ? strrchr(line, ')') : NULL;
	fclose(fp);
	if (!state || strncmp(state, ") S ", 4))
		return 0;
	fp = fopen(path, "r");
	if (!fp)
		return 0;
	*s = (struct wake_sample_idle){0};
	while (fgets(line, sizeof(line), fp)) {
		unsigned long long ms;
		unsigned int ns;
		int first, last;

		if (sscanf(line, "se.sum_exec_runtime : %llu.%n%6u%n", &ms, &first, &ns, &last) == 2) {
			if (ms > 1000000000ULL || last - first != 6 || line[last] != '\n')
				break;
			s->runtime = ms * 1000000ULL + ns;
		} else if (sscanf(line, "eevdf.delayed : %u", &delayed) == 1)
			continue;
		else if (sscanf(line, "nr_switches : %llu", &s->switches) == 1)
			continue;
	}
	ok = !ferror(fp) && s->runtime && s->switches && !delayed;
	fclose(fp);
	return ok;
}

static int wake_sample_blocked(pid_t pid, struct wake_sample_row *r)
{
	struct wake_sample_idle a, b;
	unsigned long long start, end, limit = wake_sample_wall() + 3000000000ULL;
	char path[64];

	snprintf(path, sizeof(path), "/proc/%d/sched", pid);
	/* S can be visible before switch-out completes. Start timing only
	 * after matching observations of a fully dequeued, sleeping child.
	 */
	for (;;) {
		if (wake_sample_snapshot(pid, path, &a) && !usleep(1000) &&
		    wake_sample_snapshot(pid, path, &b) &&
		    a.runtime == b.runtime && a.switches == b.switches)
			break;
		if (wake_sample_wall() >= limit)
			return 0;
		usleep(1000);
	}
	start = wake_sample_wall();
	if (!start || usleep(24000))
		return 0;
	end = wake_sample_wall();
	if (end <= start + 16000000ULL || !read_bore(path, &r->sleeping) ||
	    !wake_sample_snapshot(pid, path, &b) || a.runtime != b.runtime ||
	    a.switches != b.switches || r->sleeping.burst || !r->sleeping.penalty ||
	    !wake_sample_weight(&r->sleeping))
		return 0;
	r->blocked = end - start;
	r->baseline = b.runtime;
	return 1;
}

static int wake_sample_report(int round, const struct wake_sample_row *r, unsigned int prev)
{
	const struct bore_sample *b = &r->busy, *s = &r->sleeping;
	const struct bore_sample *f = &r->first, *l = &r->later;
	unsigned long long first_cpu, later_cpu;

	/* The clocks bound the samples from above. The busy snapshot is not
	 * the precise input to smoothing, since more CPU time precedes sleep.
	 */
	if (r->first_end <= r->baseline || r->later_end < r->first_end + 5000000ULL)
		return 0;
	first_cpu = r->first_end - r->baseline;
	later_cpu = r->later_end - r->baseline;
	printf("BORE_SAMPLE_SLEEP round=%d cpu_ns=%llu busy_ns=%llu busy_q8=%u "
	       "busy_score=%u busy_weight=%llu blocked_ns=%llu burst_ns=%llu "
	       "q8=%u score=%u weight=%llu delayed=0\n",
	       round, r->busy_cpu, b->burst, b->penalty, b->score, b->weight,
	       r->blocked, s->burst, s->penalty, s->score, s->weight);
	printf("BORE_SAMPLE_WAKE round=%d first_ns=%llu first_cpu_ns=%llu "
	       "first_q8=%u first_score=%u first_weight=%llu later_ns=%llu "
	       "later_cpu_ns=%llu later_q8=%u later_score=%u later_weight=%llu\n",
	       round, f->burst, first_cpu, f->penalty, f->score, f->weight,
	       l->burst, later_cpu, l->penalty, l->score, l->weight);
	return wake_sample_check(b, prev) && wake_sample_check(f, s->penalty) &&
	       wake_sample_check(l, s->penalty) && f->burst <= first_cpu &&
	       l->burst > f->burst && l->burst <= later_cpu && l->burst < b->burst;
}

static void test_wake_sample(int cpus)
{
	struct wake_sample_row *rows;
	int ready[2], resume[2], status = 0, ok = 0, round = 0;
	pid_t child;
	const char *stage = "fork";

	check((cpus == 1 || cpus == 4) && sysconf(_SC_NPROCESSORS_ONLN) == cpus,
	      "BORE sample CPU count");
#ifdef TEST_BORE_LIVE
	check(live_verify_ctl(cpus, 0), "BORE sample initial live mode");
#endif
	rows = mmap(NULL, sizeof(*rows) * WAKE_SAMPLE_ROUNDS, PROT_READ | PROT_WRITE,
		    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	check(rows != MAP_FAILED, "BORE sample shared");
	check(!pipe(ready) && !pipe(resume), "BORE sample pipes");
	child = fork();
	if (!child) {
		close(ready[0]);
		close(resume[1]);
		_exit(wake_sample_child(cpus, ready[1], resume[0], rows));
	}
	close(ready[1]);
	close(resume[0]);
	if (child < 0)
		goto out;
	for (round = 1; round <= WAKE_SAMPLE_ROUNDS; round++) {
		struct pollfd notify = { .fd = ready[0], .events = POLLIN };
		char token;

		stage = "ready";
		if (poll(&notify, 1, 5000) != 1 ||
		    read(ready[0], &token, 1) != 1 || token != '0' + round)
			goto out;
		stage = "blocked";
		if (!wake_sample_blocked(child, &rows[round - 1]))
			goto out;
		stage = "resume";
		if (write(resume[1], &token, 1) != 1)
			goto out;
	}
	stage = "exit";
	ok = 1;
out:
	close(ready[0]);
	close(resume[1]);
	if (child > 0) {
		if (!ok)
			kill(child, SIGKILL);
		if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
		    WEXITSTATUS(status))
			ok = 0;
	}
	if (ok) {
		stage = "sample";
		for (round = 1; round <= WAKE_SAMPLE_ROUNDS; round++) {
			unsigned int prev = round == 1 ? 0 : rows[round - 2].sleeping.penalty;

			if (!wake_sample_report(round, &rows[round - 1], prev)) {
				ok = 0;
				break;
			}
		}
	}
	if (!ok)
		printf("BORE_SAMPLE_FAIL round=%d stage=%s status=%d errno=%d\n",
		       round, stage, status, errno);
	check(!munmap(rows, sizeof(*rows) * WAKE_SAMPLE_ROUNDS), "BORE sample munmap");
	check(ok, "BORE wake sampling");
#ifdef TEST_BORE_LIVE
	check(live_verify_ctl(cpus, 0), "BORE sample final live mode");
#endif
	printf("BORE_SAMPLE_PASS cpus=%d rounds=%d\n", cpus, WAKE_SAMPLE_ROUNDS);
}

#endif
