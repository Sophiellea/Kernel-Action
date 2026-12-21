/* SPDX-License-Identifier: GPL-2.0-only */
/* Include after read_bore() in the TEST_BORE userspace init. */
#include <signal.h>

/* Run in the CPU-bound worker, never in PID 1. */
static int bore_nice_and_sleep(struct bore_sample active, const unsigned int *weights)
{
	struct sched_param param = { 0 };
	struct bore_sample s, wake;

	if (setpriority(PRIO_PROCESS, 0, 19) || getpriority(PRIO_PROCESS, 0) != 19 ||
	    !read_bore("/proc/self/sched", &s) || s.weight != (15U << 10) || !s.score)
		return 41;
	if (sched_setscheduler(0, SCHED_IDLE, &param) ||
	    sched_getscheduler(0) != SCHED_IDLE ||
	    !read_bore("/proc/self/sched", &s) || s.weight != (3U << 10))
		return 42;
	if (sched_setscheduler(0, SCHED_OTHER, &param) ||
	    sched_getscheduler(0) != SCHED_OTHER ||
	    !read_bore("/proc/self/sched", &s) || s.weight != (15U << 10))
		return 43;
	if (setpriority(PRIO_PROCESS, 0, 0) || getpriority(PRIO_PROCESS, 0) != 0)
		return 44;
	/* A single sleep can retain a smoothed penalty. Do not assert zero. */
	for (int i = 0; i < 3; i++) {
		if (usleep(30000) || !read_bore("/proc/self/sched", &wake) || wake.waiting)
			return 45;
		if (wake.burst < active.burst && wake.score < active.score &&
		    wake.score == (wake.penalty >> 8) &&
		    wake.weight == (weights[wake.score < 19 ? wake.score : 19] << 10)) {
			printf("BORE_WAKE sleeps=%d burst_ns=%llu penalty_q8=%u score=%u weight=%llu\n",
			       i + 1, wake.burst, wake.penalty, wake.score, wake.weight);
			puts("BORE_NICE19_IDLE_OTHER_SLEEP_PASS");
			return 0;
		}
	}
	return 46;
}

static volatile sig_atomic_t bore_usr1_seen;

static void bore_wait_signal(int sig)
{
	bore_usr1_seen = sig;
}

static int bore_private_waits(void)
{
	struct sigaction act = { .sa_handler = bore_wait_signal };
	struct timespec limit = { .tv_sec = 10 };
	struct timespec short_wait = { .tv_nsec = 20000000 };
	struct bore_sample s;
	int word = 0;

	/* No SA_RESTART. Only the parent observing the wait sends SIGUSR1. */
	sigemptyset(&act.sa_mask);
	if (sigaction(SIGUSR1, &act, NULL) ||
	    sigprocmask(SIG_SETMASK, &act.sa_mask, NULL))
		return 31;
	alarm(15);
	if (syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, 0, &limit, NULL, 0) != -1 ||
	    errno != EINTR || bore_usr1_seen != SIGUSR1 ||
	    !read_bore("/proc/self/sched", &s) || s.waiting)
		return 32;
	if (syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, 0, &short_wait, NULL, 0) != -1 ||
	    errno != ETIMEDOUT || !read_bore("/proc/self/sched", &s) || s.waiting)
		return 33;
	if (syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, 1, &short_wait, NULL, 0) != -1 ||
	    errno != EAGAIN || !read_bore("/proc/self/sched", &s) || s.waiting)
		return 34;
	if (nanosleep(&short_wait, NULL) ||
	    !read_bore("/proc/self/sched", &s) || s.waiting)
		return 35;
	return 0;
}

static void test_bore_wait_extra(void)
{
	struct bore_sample s;
	char path[64];
	int status, sent = 0;
	pid_t p = fork();

	check(p >= 0, "BORE private fork");
	if (!p)
		_exit(bore_private_waits());
	snprintf(path, sizeof(path), "/proc/%d/sched", p);
	for (int i = 0; i < 5000; i++) {
		pid_t done = waitpid(p, &status, WNOHANG);

		check(done >= 0, "BORE private waitpid");
		if (done == p) {
			if (!sent || !WIFEXITED(status) || WEXITSTATUS(status)) {
				printf("BORE_PRIVATE_STATUS=%d sent=%d\n", status, sent);
				stop(0);
			}
			puts("BORE_FUTEX_PRIVATE_EINTR_TIMEOUT_EAGAIN_TIMER_PASS");
			return;
		}
		if (!sent && read_bore(path, &s) && s.waiting) {
			check(!kill(p, SIGUSR1), "BORE private SIGUSR1");
			sent = 1;
		}
		usleep(1000);
	}
	errno = ETIMEDOUT;
	check(0, "BORE private worker deadline");
}
