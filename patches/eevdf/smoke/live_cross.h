/* SPDX-License-Identifier: GPL-2.0-only */
/* Four-vCPU QEMU only. Include after live_switch.h and live_hotplug.h. */
#ifndef SMOKE_LIVE_CROSS_H
#define SMOKE_LIVE_CROSS_H

struct cross_window {
	unsigned long long start, end;
	int ready, done;
};

struct cross_pair {
	unsigned long long gate;
	struct cross_window hotplug, mode;
};

struct cross_shared {
	struct live_shared busy;
	struct cross_pair pair;
};

static int cross_pin(int cpu)
{
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	return !sched_setaffinity(0, sizeof(set), &set) && sched_getcpu() == cpu;
}

/* Open both files before the common start. The two intervals describe
 * userspace observations of write(2), not kernel critical sections.
 */
static int cross_writer(struct cross_pair *pair, const struct hp_step *step, int mode)
{
	struct cross_window *w = mode ? &pair->mode : &pair->hotplug;
	int cpu = mode ? 2 : 1;
	char value = (mode ? step->enabled != 0 : step->online == 4) ? '1' : '0';
	unsigned long long gate, now;
	ssize_t n;
	int fd;

	alarm(8);
	if (!cross_pin(cpu))
		return 131;
	fd = open(mode ? HP_BORE : HP_CPU3, O_WRONLY);
	if (fd < 0)
		return 132;
	__atomic_store_n(&w->ready, 1, __ATOMIC_RELEASE);
	do {
		gate = __atomic_load_n(&pair->gate, __ATOMIC_ACQUIRE);
	} while (!gate);
	if (gate == 1)
		return 133;
	do {
		now = live_ns(CLOCK_MONOTONIC);
	} while (now && now < gate);
	if (!now || sched_getcpu() != cpu)
		return 134;
	w->start = live_ns(CLOCK_MONOTONIC);
	n = write(fd, &value, 1);
	w->end = live_ns(CLOCK_MONOTONIC);
	if (n != 1 || w->start < gate || w->end <= w->start ||
	    sched_getcpu() != cpu || close(fd))
		return 135;
	__atomic_store_n(&w->done, 1, __ATOMIC_RELEASE);
	return 0;
}

static int cross_release(struct cross_pair *pair, const struct hp_step *step)
{
	unsigned long long gate = 1;
	pid_t hp, mode;
	int hp_ok, mode_ok;

	memset(pair, 0, sizeof(*pair));
	hp = fork();
	if (!hp)
		_exit(cross_writer(pair, step, 0));
	if (hp < 0)
		return 0;
	mode = fork();
	if (!mode)
		_exit(cross_writer(pair, step, 1));
	for (int i = 0; mode > 0 && i < 1000; i++) {
		if (__atomic_load_n(&pair->hotplug.ready, __ATOMIC_ACQUIRE) &&
		    __atomic_load_n(&pair->mode.ready, __ATOMIC_ACQUIRE)) {
			unsigned long long now = live_ns(CLOCK_MONOTONIC);

			if (now)
				gate = now + 2000000ULL;
			break;
		}
		usleep(1000);
	}
	/* 1 cancels a partial launch; no writer may proceed alone. */
	__atomic_store_n(&pair->gate, gate, __ATOMIC_RELEASE);
	hp_ok = hp_wait(hp);
	mode_ok = hp_wait(mode);
	return gate > 1 && hp_ok && mode_ok &&
	       __atomic_load_n(&pair->hotplug.done, __ATOMIC_ACQUIRE) &&
	       __atomic_load_n(&pair->mode.done, __ATOMIC_ACQUIRE);
}

/* Sample only after both writes return. Reuse the single-CPU3 probe:
 * affinity must fail with EINVAL while offline and execute on 3 otherwise.
 * Also require progress by the same pinned nice-0 task in every epoch.
 */
static int cross_check(pid_t busy, const struct hp_step *step, struct live_sched *s)
{
	unsigned long long base, start, now;
	clockid_t id;
	pid_t probe;

	if (!hp_online(step->online) || !hp_slice(step, &base) ||
	    base != hp_expected(step) || !live_verify_ctl(step->online, step->gen) ||
	    clock_getcpuclockid(busy, &id))
		return 0;
	start = live_ns(id);
	probe = fork();
	if (!probe)
		_exit(hp_probe(step, base));
	if (!hp_wait(probe) || !hp_online(step->online))
		return 0;
	for (int i = 0; i < 2000; i++) {
		now = live_ns(id);
		if (!now || now < start)
			return 0;
		if (now - start >= 64000000ULL) {
			if (!live_read(busy, s) || !live_mode(s, step->online, step->gen) ||
			    s->waiting || s->enabled != step->enabled ||
			    (!s->enabled && (s->burst || s->q8)))
				return 0;
			/* The score and weight fields are read without an rq lock. */
			if (live_weight(s) && (!s->enabled ||
			    (s->burst >= (1ULL << 25) && s->score >= 3)))
				return 1;
		}
		usleep(1000);
	}
	return 0;
}

static void test_live_cross(int cpus)
{
	const struct timespec gap = { .tv_sec = 5, .tv_nsec = 200000000 };
	struct hp_step step = { 4, 6, 1 };
	struct live_sched s = {0};
	struct cross_shared *sync;
	unsigned int round, overlaps = 0;
	pid_t busy;
	int ok;

	check(cpus == 4 && hp_online(4) && live_verify_ctl(4, 6), "BORE cross entry");
	check(!nanosleep(&gap, NULL), "BORE cross printk window");
	sync = mmap(NULL, sizeof(*sync), PROT_READ | PROT_WRITE,
		    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	check(sync != MAP_FAILED, "BORE cross mmap");
	busy = fork();
	if (!busy) {
		if (!cross_pin(0) || live_spinner(&sync->busy))
			_exit(136);
		_exit(sched_getcpu() == 0 ? 0 : 137);
	}
	ok = busy > 0 && cross_check(busy, &step, &s);
	for (round = 1; ok && round <= 16; round++) {
		const struct cross_window *hp = &sync->pair.hotplug;
		const struct cross_window *mode = &sync->pair.mode;
		unsigned long long first, last, overlap;

		step.gen = 6 + round;
		step.enabled = 1U - (round & 1);
		step.online = round <= 8 ? 3 + step.enabled : 4 - step.enabled;
		if ((round == 9 && nanosleep(&gap, NULL)) ||
		    !cross_release(&sync->pair, &step) || !cross_check(busy, &step, &s)) {
			ok = 0;
			break;
		}
		first = hp->start > mode->start ? hp->start : mode->start;
		last = hp->end < mode->end ? hp->end : mode->end;
		overlap = last > first ? last - first : 0;
		overlaps += overlap > 0;
		printf("BORE_CROSS round=%u online=%u gen=%u enabled=%u base_ns=%llu "
		       "score=%u weight=%llu cpu3_run=%d hp_start=%llu hp_end=%llu "
		       "mode_start=%llu mode_end=%llu overlap_ns=%llu\n",
		       round, step.online, step.gen, s.enabled, s.base, s.score, s.weight,
		       step.online == 4, hp->start, hp->end, mode->start, mode->end, overlap);
		/* Reverse the pairing halfway through to cover all four end states.
		 * Only CPU3 changes in these two steps. Do not count them as races.
		 */
		if (round == 8 || round == 16) {
			step.online = round == 8 ? 3 : 4;
			if (!hp_write(HP_CPU3, step.online == 4) || !cross_check(busy, &step, &s)) {
				ok = 0;
				break;
			}
			printf("BORE_CROSS_RESET round=%u online=%u gen=%u enabled=%u "
			       "base_ns=%llu cpu3_run=%d\n", round, step.online, step.gen,
			       s.enabled, s.base, step.online == 4);
		}
	}
	__atomic_store_n(&sync->busy.done, 1, __ATOMIC_RELEASE);
	if (busy > 0 && !hp_wait(busy))
		ok = 0;
	if (munmap(sync, sizeof(*sync)) || !ok || !hp_online(4) || !live_verify_ctl(4, 22)) {
		printf("BORE_CROSS_FAIL round=%u online=%u gen=%u last_gen=%llu "
		       "base_ns=%llu score=%u weight=%llu\n", round, step.online, step.gen,
		       s.generation, s.base, s.score, s.weight);
		if (!hp_online(4))
			hp_write(HP_CPU3, 1);
		if (!hp_text(HP_BORE, "1\n"))
			hp_write(HP_BORE, 1);
		printf("BORE_CROSS_RESTORE online_ok=%d mode_ok=%d\n",
		       hp_online(4), hp_text(HP_BORE, "1\n"));
		stop(0);
	}
	printf("BORE_CROSS_PASS rounds=16 generation=22 online=4 overlaps=%u\n", overlaps);
}

#endif
