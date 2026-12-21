/* SPDX-License-Identifier: GPL-2.0-only */
/* Isolated four-CPU ACK guest, after live_switch.h. No kernel probes. */
#ifndef SMOKE_LIVE_CREDIT_H
#define SMOKE_LIVE_CREDIT_H

#include <poll.h>

enum { CREDIT_CPU = 3, CREDIT_CAP_NS = 16000000 };

struct credit_sample {
	unsigned long long vruntime, deadline, slice, runtime, switches;
	unsigned int delayed, switching;
};

static int credit_pin(void)
{
	cpu_set_t mask;

	CPU_ZERO(&mask);
	CPU_SET(CREDIT_CPU, &mask);
	return !sched_setaffinity(0, sizeof(mask), &mask) &&
	       sched_getcpu() == CREDIT_CPU && sched_getscheduler(0) == SCHED_OTHER;
}

static int credit_state(pid_t pid, char expected)
{
	char path[64], buf[256], *end;
	ssize_t n;
	int fd;

	snprintf(path, sizeof(path), "/proc/%d/stat", pid);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return 0;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n < 1)
		return 0;
	buf[n] = 0;
	end = strrchr(buf, ')');
	return end && end[1] == ' ' && end[2] == expected;
}

/* ACK PN() uses signed milliseconds with six fractional digits. Keep the
 * integer nanoseconds exactly. The warmup puts both values above zero.
 * eevdf.deadline and eevdf.slice are already raw nanoseconds.
 */
static int credit_sample_task(pid_t pid, struct credit_sample *s)
{
	char path[64], line[256];
	unsigned int seen = 0;
	FILE *fp;

	snprintf(path, sizeof(path), "/proc/%d/sched", pid);
	fp = fopen(path, "r");
	if (!fp)
		return 0;
	*s = (struct credit_sample){0};
	while (fgets(line, sizeof(line), fp)) {
		long long ms;
		unsigned int ns;
		int first, last;

		if (sscanf(line, "se.vruntime : %lld.%n%6u%n", &ms, &first, &ns, &last) == 2 ||
		    sscanf(line, "se.sum_exec_runtime : %lld.%n%6u%n", &ms, &first, &ns, &last) == 2) {
			if (ms < 0 || ms > 1000000000LL || last - first != 6 ||
			    line[last] != '\n')
				break;
			if (line[3] == 'v') {
				s->vruntime = (unsigned long long)ms * 1000000ULL + ns;
				seen |= 1;
			} else {
				s->runtime = (unsigned long long)ms * 1000000ULL + ns;
				seen |= 2;
			}
		} else if (sscanf(line, "eevdf.deadline : %llu", &s->deadline) == 1)
			seen |= 4;
		else if (sscanf(line, "eevdf.slice : %llu", &s->slice) == 1)
			seen |= 8;
		else if (sscanf(line, "eevdf.delayed : %u", &s->delayed) == 1)
			seen |= 16;
		else if (sscanf(line, "nr_switches : %llu", &s->switches) == 1)
			seen |= 32;
		else if (sscanf(line, "bore.switching : %u", &s->switching) == 1)
			seen |= 64;
	}
	if (ferror(fp))
		seen = 0;
	fclose(fp);
	return seen == 127 && !s->delayed && !s->switching;
}

/* Advance the local fair clock past the credit cap. Two short burst
 * boundaries clear the warmup's smoothed penalty before the pipe sleep.
 */
static int credit_waiter(int ready, int wake)
{
	volatile unsigned long v = 1;
	unsigned long long start;
	char byte;

	alarm(12);
	if (!credit_pin() || setpriority(PRIO_PROCESS, 0, 0))
		return 151;
	start = live_ns(CLOCK_THREAD_CPUTIME_ID);
	do {
		for (int j = 0; j < 8192; j++)
			v = v * 1664525UL + 1013904223UL;
	} while (live_ns(CLOCK_THREAD_CPUTIME_ID) - start < 48000000ULL);
	if (sched_yield() || sched_yield() || write(ready, "r", 1) != 1)
		return 152;
	if (read(wake, &byte, 1) != 1 || byte != 'w' || sched_getcpu() != CREDIT_CPU)
		return 153;
	return 0;
}

static int credit_mode(pid_t p, int cpus, unsigned int gen)
{
	struct live_sched s;

	return live_read(p, &s) && live_mode(&s, cpus, gen) && !s.waiting &&
	       !s.q8 && !s.burst && live_weight(&s);
}

/* A separate, time-limited sibling does the actual write and snapshot.
 * Its FIFO window ends before evaluating the deadline or writing the log.
 * PID 1 keeps its normal policy and supervises both children.
 */
static int credit_observe(pid_t p, int wake, const char *name, int cpus,
			  unsigned int from, unsigned int to,
			  const struct credit_sample *before, unsigned long long since)
{
	struct sched_param rt = { .sched_priority = 1 }, normal = {0};
	const struct rlimit budget = { .rlim_cur = 500000, .rlim_max = 500000 };
	struct credit_sample after = {0};
	unsigned long long now, slice = (to & 1) ? 2100000ULL : 4000000ULL;
	long long expected = (to & 1) ? 2100000LL : 2000000LL;
	long long delta;
	int ok;

	alarm(4);
	if (!credit_pin() || setrlimit(RLIMIT_RTTIME, &budget) ||
	    !credit_state(p, 'S') || !credit_mode(p, cpus, to))
		return 154;
	if (from == to && !(to & 1))
		expected -= CREDIT_CAP_NS;
	if (sched_setscheduler(0, SCHED_FIFO, &rt))
		return 155;
	now = live_ns(CLOCK_MONOTONIC);
	ok = now > since && now - since >= CREDIT_CAP_NS && write(wake, "w", 1) == 1 &&
	     credit_state(p, 'R') && credit_sample_task(p, &after) &&
	     credit_mode(p, cpus, to) && credit_state(p, 'R');
	if (sched_setscheduler(0, SCHED_OTHER, &normal) || sched_getscheduler(0) != SCHED_OTHER)
		return 156;
	delta = (long long)after.deadline - (long long)after.vruntime;
	if (!ok || before->runtime != after.runtime || before->switches != after.switches ||
	    after.vruntime <= CREDIT_CAP_NS || after.slice != slice || delta != expected) {
		printf("BORE_CREDIT_FAIL case=%s sample=%d runtime=%llu/%llu switches=%llu/%llu "
		       "slice_ns=%llu vruntime_ns=%llu deadline_ns=%llu delta_ns=%lld\n",
		       name, ok, before->runtime, after.runtime, before->switches,
		       after.switches, after.slice, after.vruntime, after.deadline, delta);
		return 157;
	}
	printf("BORE_CREDIT case=%s start=%u gen=%u slice_ns=%llu delta_ns=%lld "
	       "exec_delta_ns=%llu vruntime_ns=%llu deadline_ns=%llu sleep_ns=%llu\n",
	       name, from, to, after.slice, delta, after.runtime - before->runtime,
	       after.vruntime, after.deadline, now - since);
	return 0;
}

static int credit_case(const char *name, int cpus, unsigned int from, unsigned int to)
{
	struct credit_sample before, check_sleep;
	int ready[2], wake[2], ok = 0;
	unsigned long long limit, since;
	pid_t p, observer;
	char byte;
	const char *step = "ready";

	if (!live_verify_ctl(cpus, from) || pipe(ready))
		return 0;
	if (pipe(wake)) {
		close(ready[0]);
		close(ready[1]);
		return 0;
	}
	p = fork();
	if (!p) {
		close(ready[0]);
		close(wake[1]);
		_exit(credit_waiter(ready[1], wake[0]));
	}
	close(ready[1]);
	close(wake[0]);
	struct pollfd notify = { .fd = ready[0], .events = POLLIN };
	if (p < 0 || poll(&notify, 1, 4000) != 1 ||
	    read(ready[0], &byte, 1) != 1 || byte != 'r')
		goto out;
	step = "park";
	limit = live_ns(CLOCK_MONOTONIC) + 2000000000ULL;
	/* S may appear briefly before switch-out accounting has completed.
	 * Require a second unchanged observation before starting the timer.
	 */
	for (;;) {
		if (credit_state(p, 'S') && credit_sample_task(p, &before) &&
		    credit_mode(p, cpus, from) && !usleep(1000) &&
		    credit_state(p, 'S') && credit_sample_task(p, &check_sleep) &&
		    before.runtime == check_sleep.runtime &&
		    before.switches == check_sleep.switches)
			break;
		if (live_ns(CLOCK_MONOTONIC) >= limit)
			goto out;
		usleep(1000);
	}
	since = live_ns(CLOCK_MONOTONIC);
	if (!since || !before.runtime || !before.switches || usleep(30000))
		goto out;
	step = "switch";
	for (unsigned int gen = from + 1; gen <= to; gen++)
		if (!live_write(gen & 1 ? "0" : "1", 0, cpus, gen) ||
		    !credit_state(p, 'S') || !credit_mode(p, cpus, gen))
			goto out;
	step = "unchanged";
	if (!credit_state(p, 'S') || !credit_sample_task(p, &check_sleep) ||
	    before.runtime != check_sleep.runtime || before.switches != check_sleep.switches)
		goto out;
	step = "snapshot";
	observer = fork();
	if (!observer)
		_exit(credit_observe(p, wake[1], name, cpus, from, to, &before, since));
	ok = observer > 0 && live_reap(observer, 0);
out:
	close(ready[0]);
	close(wake[1]);
	if (p > 0 && !live_reap(p, !ok))
		ok = 0;
	if (!ok)
		printf("BORE_CREDIT_CASE_FAIL case=%s step=%s\n", name, step);
	return ok;
}

static void test_credit(int cpus)
{
	check(cpus == 4 && credit_case("same", cpus, 2, 2), "BORE same-generation credit");
	check(credit_case("cross", cpus, 2, 4), "BORE cross-generation credit");
	check(live_write("0", 0, cpus, 5) && credit_case("off", cpus, 5, 5),
	      "BORE plain EEVDF credit control");
	check(live_write("1", 0, cpus, 6), "BORE credit final state");
	puts("BORE_CREDIT_PASS cases=3 generation=6");
}

#endif
