/* SPDX-License-Identifier: GPL-2.0-only */
/* ACK 6.1 QEMU init, after check() and stop(). No mode changes here. */
#ifndef SMOKE_LIVE_ATTR_H
#define SMOKE_LIVE_ATTR_H

#include <signal.h>
#include <sys/mman.h>
#include <sys/syscall.h>

/* Linux sched_attr, SCHED_ATTR_SIZE_VER1. Avoid redefining sched_param
 * by including the UAPI scheduling types alongside glibc's sched.h.
 */
struct attr_abi {
	unsigned int size, policy;
	unsigned long long flags;
	int nice;
	unsigned int priority;
	unsigned long long runtime, deadline, period;
	unsigned int util_min, util_max;
};

_Static_assert(sizeof(struct attr_abi) == 56, "sched_attr v1 size");
#define ATTR_FORK_RESET 1ULL /* SCHED_FLAG_RESET_ON_FORK */

static const unsigned long long attr_requests[] = {
	0, 99999, 100000, 3000000, 100000000, 100000001, 0
};
enum { ATTR_CASES = sizeof(attr_requests) / sizeof(attr_requests[0]) };

struct attr_mode {
	unsigned int gen, on;
	unsigned long long slice;
};

struct attr_sample {
	struct attr_abi api;
	unsigned long long slice;
	unsigned int delay;
};

struct attr_results {
	struct attr_sample cases[ATTR_CASES], parent, child;
};

static int attr_set(int nice_val, unsigned long long flags, unsigned long long runtime)
{
	struct attr_abi a = {
		.size = sizeof(a), .policy = SCHED_OTHER, .flags = flags,
		.nice = nice_val, .runtime = runtime
	};

	return syscall(SYS_sched_setattr, 0, &a, 0) == 0;
}

static int attr_get(struct attr_abi *a, int nice_val, unsigned long long flags)
{
	int observed_nice;

	/* A missing runtime copy must not look like a kernel-written zero. */
	memset(a, 0xa5, sizeof(*a));
	if (syscall(SYS_sched_getattr, 0, a, sizeof(*a), 0) ||
	    a->size != sizeof(*a) || a->policy != SCHED_OTHER || a->priority ||
	    a->flags != flags || a->nice != nice_val || a->runtime ||
	    a->deadline || a->period)
		return 0;
	/* A legitimate nice value of -1 also requires checking errno. */
	errno = 0;
	observed_nice = getpriority(PRIO_PROCESS, 0);
	return !errno && observed_nice == nice_val &&
	       sched_getscheduler(0) == (SCHED_OTHER | (flags ? SCHED_RESET_ON_FORK : 0));
}

static int attr_observe(const struct attr_mode *m, int nice_val, unsigned long long flags,
			struct attr_sample *s)
{
	char line[256], version[32] = "";
	unsigned int seen = 0, enabled = 2, switching = 1;
	unsigned long long generation = ~0ULL, base = 0;
	int policy = -1, prio = -1;
	FILE *fp;

	if (!attr_get(&s->api, nice_val, flags))
		return 0;
	fp = fopen("/proc/self/sched", "r");
	if (!fp)
		return 0;
	while (fgets(line, sizeof(line), fp)) {
		if (sscanf(line, "eevdf.slice : %llu", &s->slice) == 1)
			seen |= 1;
		else if (sscanf(line, "eevdf.delay_dequeue : %u", &s->delay) == 1)
			seen |= 2;
		else if (sscanf(line, "policy : %d", &policy) == 1)
			seen |= 4;
		else if (sscanf(line, "prio : %d", &prio) == 1)
			seen |= 8;
		else if (sscanf(line, "bore.version : %31s", version) == 1)
			seen |= 16;
		else if (sscanf(line, "bore.enabled : %u", &enabled) == 1)
			seen |= 32;
		else if (sscanf(line, "bore.generation : %llu", &generation) == 1)
			seen |= 64;
		else if (sscanf(line, "bore.switching : %u", &switching) == 1)
			seen |= 128;
		else if (sscanf(line, "eevdf.base_slice_ns : %llu", &base) == 1)
			seen |= 256;
	}
	if (ferror(fp))
		seen = 0;
	fclose(fp);
	if ((seen & 15) != 15 || s->slice != m->slice || s->delay != 1 ||
	    policy != SCHED_OTHER || prio != 120 + nice_val)
		return 0;
	/* 0005 has no BORE fields. 0006 adds the version but no live controls. */
#ifndef TEST_BORE_LIVE
	if (!m->gen && !(seen & (32 | 64 | 128 | 256)))
		return m->on ? seen == 31 && !strcmp(version, "7.0.3") : seen == 15;
#endif
	return seen == 511 && !strcmp(version, "7.0.3") && !switching &&
	       enabled == m->on && generation == m->gen && base == m->slice;
}

static int attr_join(pid_t child)
{
	int status;
	pid_t done;

	if (child <= 0)
		return 0;
	do {
		done = waitpid(child, &status, 0);
	} while (done < 0 && errno == EINTR);
	return done == child && WIFEXITED(status) && !WEXITSTATUS(status);
}

/* Only this short-lived worker changes its own attributes. Its child
 * inspects inherited state before making any scheduler changes.
 */
static int attr_worker(const struct attr_mode *m, struct attr_results *r)
{
	struct attr_sample before;
	pid_t child;

	alarm(12);
	if (!attr_observe(m, 0, 0, &before))
		return 151;
	for (int i = 0; i < ATTR_CASES; i++) {
		struct attr_sample *s = &r->cases[i];

		/* Check both immediately and after a blocking sleep / requeue. */
		if (!attr_set(0, 0, attr_requests[i]) || !attr_observe(m, 0, 0, s) ||
		    usleep(2000) || !attr_observe(m, 0, 0, s)) {
			printf("SCHED_ATTR_FAIL gen=%u index=%d request_ns=%llu "
			       "runtime_ns=%llu slice_ns=%llu errno=%d\n",
			       m->gen, i, attr_requests[i], s->api.runtime, s->slice, errno);
			return 152;
		}
	}
	if (!attr_set(-1, ATTR_FORK_RESET, 0) ||
	    !attr_observe(m, -1, ATTR_FORK_RESET, &r->parent))
		return 153;
	child = fork();
	if (!child) {
		alarm(5);
		_exit(attr_observe(m, 0, 0, &r->child) ? 0 : 154);
	}
	if (!attr_join(child))
		return 155;
	/* The reset applies only to the child. */
	if (!attr_observe(m, -1, ATTR_FORK_RESET, &r->parent))
		return 156;
	return 0;
}

/* Isolated QEMU workers only. Keep full affinity for DL admission. */
#define TEST_DL_POLICY 6U

static int dl_roundtrip(pid_t target)
{
	struct attr_abi d = {
		.size = sizeof(d), .policy = TEST_DL_POLICY,
		.runtime = 2000000, .deadline = 12000000, .period = 20000000
	};
	struct attr_abi f = { .size = sizeof(f), .policy = SCHED_OTHER, .nice = 5 };
	struct attr_abi got;

	if (syscall(SYS_sched_setattr, target, &d, 0))
		return 171;
	memset(&got, 0xa5, sizeof(got));
	if (syscall(SYS_sched_getattr, target, &got, sizeof(got), 0) ||
	    got.size != sizeof(got) || got.policy != d.policy || got.flags ||
	    got.priority || got.runtime != d.runtime || got.deadline != d.deadline ||
	    got.period != d.period || sched_getscheduler(target) != (int)d.policy)
		return 172;
	if (syscall(SYS_sched_setattr, target, &f, 0))
		return 173;
	return 0;
}

static int dl_fair_state(const struct attr_mode *m)
{
	struct attr_sample s;
	unsigned long long weight = 0;
	char line[256];
	FILE *fp;

	if (!attr_observe(m, 5, 0, &s))
		return 174;
	fp = fopen("/proc/self/sched", "r");
	if (!fp)
		return 175;
	while (fgets(line, sizeof(line), fp))
		if (sscanf(line, "se.load.weight : %llu", &weight) == 1)
			break;
	fclose(fp);
	if (weight != (335ULL << 10))
		return 176;
	if (usleep(3000) || !attr_observe(m, 5, 0, &s))
		return 177;
	return 0;
}

static int dl_sleeping(pid_t pid)
{
	char path[64], line[256], state = '?';
	FILE *fp;

	snprintf(path, sizeof(path), "/proc/%d/status", pid);
	fp = fopen(path, "r");
	if (!fp)
		return 0;
	while (fgets(line, sizeof(line), fp))
		if (sscanf(line, "State: %c", &state) == 1)
			break;
	fclose(fp);
	return state == 'S';
}

static void test_dl_return(const struct attr_mode *m, int remote)
{
	int gate[2], ready[2], rc = 0;
	char c;
	pid_t child;

	check(!pipe(gate) && !pipe(ready), "SCHED_DL_FAIL pipe");
	child = fork();
	check(child >= 0, "SCHED_DL_FAIL fork");
	if (!child) {
		alarm(8);
		close(gate[1]);
		close(ready[0]);
		if (remote) {
			if (write(ready[1], "r", 1) != 1 || read(gate[0], &c, 1) != 1)
				_exit(178);
		} else {
			rc = dl_roundtrip(0);
		}
		if (!rc)
			rc = dl_fair_state(m);
		if (rc)
			printf("SCHED_DL_FAIL child=%d remote=%d errno=%d\n", rc, remote, errno);
		_exit(rc);
	}
	close(gate[0]);
	close(ready[1]);
	if (remote) {
		if (read(ready[0], &c, 1) != 1)
			rc = 179;
		for (int i = 0; !rc && i < 200 && !dl_sleeping(child); i++)
			usleep(1000);
		if (!rc && !dl_sleeping(child))
			rc = 180;
		if (!rc)
			rc = dl_roundtrip(child);
		if (!rc && !dl_sleeping(child))
			rc = 181;
		if (!rc && write(gate[1], "g", 1) != 1)
			rc = 182;
		if (rc)
			printf("SCHED_DL_FAIL parent=%d errno=%d\n", rc, errno);
	}
	close(ready[0]);
	close(gate[1]);
	check(attr_join(child) && !rc, "SCHED_DL_FAIL exit");
	printf("SCHED_DL_PASS gen=%u on=%u remote=%d runtime_ns=2000000 "
	       "deadline_ns=12000000 period_ns=20000000 nice=5 weight=343040 "
	       "slice_ns=%llu delay=1\n", m->gen, m->on, remote, m->slice);
}

static void test_attr(int cpus, unsigned int gen, int on)
{
	struct attr_mode mode = { .gen = gen, .on = (unsigned int)on };
	struct attr_abi main_attr;
	struct attr_results *r;
	unsigned int factor = 1;
	pid_t worker;

	check(cpus > 0 && cpus == sysconf(_SC_NPROCESSORS_ONLN) &&
	      (on == 0 || on == 1) && attr_get(&main_attr, 0, 0), "SCHED_ATTR_FAIL entry");
	for (int n = cpus < 8 ? cpus : 8; n > 1; n >>= 1)
		factor++;
	/* ACK arm64 CONFIG_HZ=250. BORE rounds 2 ms up to one tick. */
	mode.slice = on ? 4000000ULL : 700000ULL * factor;
	test_dl_return(&mode, 0);
	test_dl_return(&mode, 1);
	r = mmap(NULL, sizeof(*r), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS,
		 -1, 0);
	check(r != MAP_FAILED, "SCHED_ATTR_FAIL shared");
	worker = fork();
	if (!worker) {
		int rc = attr_worker(&mode, r);

		if (rc)
			printf("SCHED_ATTR_FAIL gen=%u on=%d rc=%d errno=%d\n",
			       gen, on, rc, errno);
		_exit(rc);
	}
	if (!attr_join(worker) || !attr_get(&main_attr, 0, 0)) {
		printf("SCHED_ATTR_FAIL gen=%u on=%d stage=exit errno=%d\n", gen, on, errno);
		munmap(r, sizeof(*r));
		stop(0);
	}
	for (int i = 0; i < ATTR_CASES; i++) {
		const struct attr_sample *s = &r->cases[i];

		printf("SCHED_ATTR gen=%u on=%d index=%d request_ns=%llu runtime_ns=%llu "
		       "slice_ns=%llu delay=%u\n", gen, on, i, attr_requests[i],
		       s->api.runtime, s->slice, s->delay);
	}
	printf("SCHED_ATTR_RESET gen=%u on=%d parent_nice=%d parent_flags=%llu "
	       "child_nice=%d child_flags=%llu child_slice_ns=%llu\n",
	       gen, on, r->parent.api.nice, r->parent.api.flags, r->child.api.nice,
	       r->child.api.flags, r->child.slice);
	check(!munmap(r, sizeof(*r)), "SCHED_ATTR_FAIL munmap");
	printf("SCHED_ATTR_PASS gen=%u on=%d cases=%d reset=1 main_nice=%d slice_ns=%llu\n",
	       gen, on, ATTR_CASES, main_attr.nice, mode.slice);
}

#undef ATTR_FORK_RESET
#endif
