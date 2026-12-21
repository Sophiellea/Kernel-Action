// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#if defined(TEST_BORE_ON)
#ifndef TEST_BORE
#define TEST_BORE 1
#endif
#define EXPECT_BORE 1
#elif defined(TEST_BORE_OFF)
#define EXPECT_BORE 0
#endif
#if defined(TEST_RFKILL) || defined(TEST_BORE)
#include <sys/syscall.h>
#endif
#ifdef TEST_BORE
#include <linux/futex.h>
#include <sys/mman.h>
#endif
#if defined(TEST_BORE) || defined(TEST_BORE_OFF)
#include <time.h>
#endif
#include <unistd.h>
#ifdef TEST_TMPFS
#include <stdint.h>
#include <sys/xattr.h>
#endif

static void stop(int ok)
{
	printf("\nSCHED_SMOKE_%s\n", ok ? "PASS" : "FAIL");
	usleep(50000);
	reboot(RB_POWER_OFF);
	for (;;) pause();
}

static void check(int ok, const char *msg)
{
	if (!ok) {
		perror(msg);
		stop(0);
	}
}

#ifdef TEST_BORE_LIVE
#include "live_switch.h"
#ifdef TEST_BORE_STRESS
#include "live_pi.h"
#include "live_stress.h"
#endif
#endif

#if defined(TEST_BORE) || defined(TEST_BORE_OFF)
struct bore_sample {
	unsigned long long burst, weight, base_slice;
	unsigned int penalty, score, waiting;
};

static int read_bore(const char *path, struct bore_sample *s)
{
	FILE *fp = fopen(path, "r");
	char line[256], version[32] = "";
	unsigned int delay = 0, seen = 0;
#ifdef EXPECT_BORE
	unsigned int enabled = 2;
	unsigned long long generation = 1;
#endif

	if (!fp)
		return 0;
	*s = (struct bore_sample){0};
	while (fgets(line, sizeof(line), fp)) {
		if (sscanf(line, "eevdf.delay_dequeue : %u", &delay) == 1)
			seen |= 1;
		else if (sscanf(line, "bore.version : %31s", version) == 1)
			seen |= 2;
		else if (sscanf(line, "bore.burst_time : %llu", &s->burst) == 1)
			seen |= 4;
		else if (sscanf(line, "bore.penalty : %u", &s->penalty) == 1)
			seen |= 8;
		else if (sscanf(line, "bore.score : %u", &s->score) == 1)
			seen |= 16;
		else if (sscanf(line, "bore.futex_waiting : %u", &s->waiting) == 1)
			seen |= 32;
		else if (sscanf(line, "se.load.weight : %llu", &s->weight) == 1)
			seen |= 64;
#ifdef EXPECT_BORE
		else if (sscanf(line, "bore.enabled : %u", &enabled) == 1)
			seen |= 128;
		else if (sscanf(line, "bore.generation : %llu", &generation) == 1)
			seen |= 256;
		else if (sscanf(line, "eevdf.base_slice_ns : %llu", &s->base_slice) == 1)
			seen |= 512;
#endif
	}
	if (ferror(fp))
		seen = 0;
	fclose(fp);
#ifdef EXPECT_BORE
	if (enabled != EXPECT_BORE || generation || !s->base_slice || seen != 1023)
		return 0;
#else
	if (seen != 127)
		return 0;
#endif
	return !strcmp(version, "7.0.3") && delay == 1 &&
	       s->score <= 39 && s->penalty <= 10239 && s->waiting <= 1;
}

#ifdef EXPECT_BORE
static unsigned long long check_bore_boot(int cpus)
{
	struct bore_sample s;
	struct stat st;
	char value[8];
	int fd = open("/proc/sys/kernel/sched_bore", O_RDONLY);

	check(fd >= 0, "sched_bore open");
	check(!fstat(fd, &st) && (st.st_mode & 0777) == 0444, "sched_bore mode");
	check(read(fd, value, sizeof(value)) == 2 &&
	      value[0] == '0' + EXPECT_BORE && value[1] == '\n', "sched_bore value");
	close(fd);
	check(read_bore("/proc/self/sched", &s) && !s.waiting, "BORE boot fields");
	if (!EXPECT_BORE) {
		unsigned int factor = 1;

		for (int n = cpus < 8 ? cpus : 8; n > 1; n >>= 1)
			factor++;
		if (s.base_slice != 700000ULL * factor)
			printf("BORE_OFF_SLICE_MISMATCH expected=%u actual=%llu\n",
			       700000U * factor, s.base_slice);
		check(s.base_slice == 700000ULL * factor, "EEVDF OFF LOG scaling");
	}
	return s.base_slice;
}
#endif

static long long cpu_ns(void)
{
	struct timespec t;

	if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t))
		_exit(20);
	return t.tv_sec * 1000000000LL + t.tv_nsec;
}
#endif

#ifdef TEST_BORE_OFF
static int bore_off_worker(void)
{
	volatile unsigned long v = 1;

	alarm(15);
	for (int nice_val = 0; nice_val <= 5; nice_val += 5) {
		struct bore_sample s;
		long long start, elapsed;
		unsigned int expected = (nice_val ? 335U : 1024U) << 10;

		if (setpriority(PRIO_PROCESS, 0, nice_val) ||
		    getpriority(PRIO_PROCESS, 0) != nice_val)
			return 51;
		start = cpu_ns();
		do {
			for (int j = 0; j < 65536; j++)
				v = v * 1664525UL + 1013904223UL;
			elapsed = cpu_ns() - start;
		} while (elapsed < 64000000LL);
		if (!read_bore("/proc/self/sched", &s))
			return 52;
		printf("BORE_OFF nice=%d cpu_ns=%lld burst_ns=%llu penalty_q8=%u score=%u weight=%llu\n",
		       nice_val, elapsed, s.burst, s.penalty, s.score, s.weight);
		if (s.burst || s.penalty || s.score || s.waiting || s.weight != expected)
			return 53;
	}
	return 0;
}

static void test_bore_off(void)
{
	int status;
	pid_t p = fork();

	check(p >= 0, "BORE OFF fork");
	if (!p)
		_exit(bore_off_worker());
	for (int i = 0; i < 5000; i++) {
		pid_t done = waitpid(p, &status, WNOHANG);

		check(done >= 0, "BORE OFF waitpid");
		if (done == p) {
			if (!WIFEXITED(status) || WEXITSTATUS(status)) {
				printf("BORE_OFF_WORKER_STATUS=%d\n", status);
				stop(0);
			}
			puts("BORE_OFF_NICE0_NICE5_PASS");
			puts("SCHED_SMOKE_BORE=7.0.3");
			return;
		}
		usleep(1000);
	}
	errno = ETIMEDOUT;
	check(0, "BORE OFF worker deadline");
}
#endif

#if defined(TEST_BORE) && !defined(TEST_BORE_OFF)
#include "bore_wait_extra.h"

static int bore_worker(int *word)
{
	/* ACK sched_prio_to_weight for nice 0..19; arm64 scales by 2^10. */
	static const unsigned int weights[] = {
		1024, 820, 655, 526, 423, 335, 272, 215, 172, 137,
		110, 87, 70, 56, 45, 36, 29, 23, 18, 15
	};
	struct timespec timeout = { .tv_sec = 10 };
	struct bore_sample s;
	volatile unsigned long v = 1;

	alarm(20);
	if (setpriority(PRIO_PROCESS, 0, 0))
		return 21;
	if (syscall(SYS_futex, word, FUTEX_WAIT, 0, &timeout, NULL, 0) != 0)
		return 22;
	if (!read_bore("/proc/self/sched", &s) || s.waiting)
		return 23;
	if (syscall(SYS_futex, word, FUTEX_WAIT, 1, &timeout, NULL, 0) != -1 ||
	    errno != EAGAIN || !read_bore("/proc/self/sched", &s) || s.waiting)
		return 24;

	/* At 2^25 ns the default Q8 penalty reaches 768. Sample again if
	 * a tick updated one of the lockless /proc fields during the read.
	 */
	for (int i = 0; i < 8; i++) {
		long long start = cpu_ns();

		do {
			for (int j = 0; j < 65536; j++)
				v = v * 1664525UL + 1013904223UL;
		} while (cpu_ns() - start < 64000000LL);
		if (!read_bore("/proc/self/sched", &s) || s.waiting)
			return 25;
		if (s.burst >= (1ULL << 25) && s.penalty >= 768 &&
		    s.score == (s.penalty >> 8) &&
		    s.weight == (weights[s.score < 19 ? s.score : 19] << 10)) {
			printf("BORE_ACTIVE burst_ns=%llu penalty_q8=%u score=%u weight=%llu\n",
			       s.burst, s.penalty, s.score, s.weight);
			return bore_nice_and_sleep(s, weights);
		}
	}
	printf("BORE_MISMATCH burst_ns=%llu penalty_q8=%u score=%u weight=%llu\n",
	       s.burst, s.penalty, s.score, s.weight);
	return 26;
}

static void test_bore(void)
{
	struct bore_sample s;
	int status, *word;
	char path[64];
	pid_t p;

	check(read_bore("/proc/self/sched", &s) && !s.waiting, "BORE fields");
	word = mmap(NULL, sizeof(*word), PROT_READ | PROT_WRITE,
		    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	check(word != MAP_FAILED, "BORE shared futex");
	p = fork();
	check(p >= 0, "BORE fork");
	if (!p)
		_exit(bore_worker(word));
	snprintf(path, sizeof(path), "/proc/%d/sched", p);
	/* Wait for the actual blocked interval, not a guessed delay. */
	for (int i = 0; i < 3000; i++) {
		check(read_bore(path, &s), "BORE child fields");
		if (s.waiting)
			break;
		usleep(1000);
	}
	check(s.waiting == 1, "BORE missing futex flag");
	check(syscall(SYS_futex, word, FUTEX_WAKE, 1, NULL, NULL, 0) == 1,
	      "BORE futex wake");
	check(waitpid(p, &status, 0) == p, "BORE waitpid");
	if (!WIFEXITED(status) || WEXITSTATUS(status)) {
		printf("BORE_WORKER_STATUS=%d\n", status);
		stop(0);
	}
	check(!munmap(word, sizeof(*word)), "BORE munmap");
	puts("BORE_FUTEX_WAIT_WAKE_EAGAIN_PASS");
	puts("SCHED_SMOKE_BORE=7.0.3");
}
#endif

#ifdef TEST_TMPFS
static void test_tmpfs(void)
{
	/* Linux xattr ACL v2, little-endian arm64, three base entries. */
	const struct {
		uint32_t version;
		struct { uint16_t tag, perm; uint32_t id; } entry[3];
	} acl = { 2, {{1, 7, UINT32_MAX}, {4, 5, UINT32_MAX}, {32, 0, UINT32_MAX}} };
	unsigned char buf[sizeof(acl)];
	const char *dir = "/tmpfs";
	const char *attr = "trusted.houji";
	const char *def = "system.posix_acl_default";

	check(!mkdir(dir, 0700), "mkdir tmpfs");
	check(!mount("tmpfs", dir, "tmpfs", 0, "size=1M"), "mount tmpfs");
	check(!setxattr(dir, attr, "ok", 2, 0), "set trusted xattr");
	check(getxattr(dir, attr, buf, sizeof(buf)) == 2 && !memcmp(buf, "ok", 2),
	      "read trusted xattr");
	check(!setxattr(dir, def, &acl, sizeof(acl), 0), "set default ACL");
	check(getxattr(dir, def, buf, sizeof(buf)) == (ssize_t)sizeof(acl) &&
	      !memcmp(buf, &acl, sizeof(acl)), "read default ACL");
	check(!umount(dir), "umount tmpfs");
	puts("TMPFS_XATTR_ACL_PASS");
}
#endif

#ifdef TEST_RFKILL
/* Test the signed module from the exact system_dlkm staging archive. */
static void test_rfkill(void)
{
	int fd = open("/rfkill.ko", O_RDONLY | O_CLOEXEC);

	check(fd >= 0, "open paired rfkill");
	check(syscall(SYS_finit_module, fd, "", 0) == 0, "load paired rfkill");
	close(fd);
	check(!access("/sys/module/rfkill", F_OK), "rfkill module");
	check(!access("/sys/class/rfkill", F_OK), "rfkill class");
	puts("GKI_RFKILL_LOAD_PASS");
}
#endif

static void write_file(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY);
	check(fd >= 0, path);
	check(write(fd, text, strlen(text)) == (ssize_t)strlen(text), path);
	close(fd);
}

/*
 * Exercise remote changes across blocking reads. The child cannot exit
 * until the last write. A /proc observation is a sample, not a guarantee
 * that a particular interleaving occurred between syscalls.
 */
static void exercise_sleepers(int n)
{
	int ready[2], wake[2], i, status, samples = 0;
	char path[64], buf[4096], token = 0;
	cpu_set_t cpus;
	pid_t p;

	check(!pipe(ready) && !pipe(wake), "pipe");
	p = fork();
	check(p >= 0, "fork sleeper");
	if (!p) {
		volatile unsigned long v = 1;

		close(ready[0]);
		close(wake[1]);
		for (i = 0; i < 128; i++) {
			for (int j = 0; j < 320000; j++)
				v = v * 1664525UL + 1013904223UL;
			if (write(ready[1], &token, 1) != 1 || read(wake[0], &token, 1) != 1)
				_exit(12);
		}
		_exit(0);
	}
	close(ready[1]);
	close(wake[0]);
	snprintf(path, sizeof(path), "/proc/%d/sched", p);
	for (i = 0; i < 128; i++) {
		int fd, len;
		char *flag;

		check(read(ready[0], &token, 1) == 1, "ready");
		fd = open(path, O_RDONLY);
		check(fd >= 0, "sleeper sched");
		len = read(fd, buf, sizeof(buf) - 1);
		close(fd);
		check(len > 0, "read sleeper sched");
		buf[len] = 0;
		flag = strstr(buf, "eevdf.delayed");
		if (flag && strchr(flag, ':') && atoi(strchr(flag, ':') + 1))
			samples++;
		check(!setpriority(PRIO_PROCESS, p, i % 5), "remote nice");
		CPU_ZERO(&cpus);
		CPU_SET(i % n, &cpus);
		check(!sched_setaffinity(p, sizeof(cpus), &cpus), "remote affinity");
		check(write(wake[1], &token, 1) == 1, "wake");
	}
	close(ready[0]);
	close(wake[1]);
	check(waitpid(p, &status, 0) == p && WIFEXITED(status) && !WEXITSTATUS(status),
	      "sleeper exit");
	printf("SCHED_SMOKE_DELAYED_SAMPLES=%d\n", samples);
	puts("SCHED_SMOKE_REMOTE_UPDATES=128");
}

#ifdef TEST_BORE_TIMING
#include "live_timing.h"
#endif

#ifdef TEST_BORE_GROUPS
#include "live_groups.h"
#include "live_queue.h"
#endif

#ifdef TEST_HOTPLUG
#include "live_hotplug.h"
#endif

#ifdef TEST_BORE_CROSS
#include "live_cross.h"
#include "live_long.h"
#endif

int main(void)
{
	int i, j, n, fd, status;
	char buf[4096];

	fd = open("/dev/ttyAMA0", O_RDWR | O_NOCTTY);
	if (fd >= 0) {
		dup2(fd, 0);
		dup2(fd, 1);
		dup2(fd, 2);
		if (fd > 2)
			close(fd);
	}
	setbuf(stdout, NULL);
	puts("\nSCHED_SMOKE_INIT");
	check(mount("proc", "/proc", "proc", 0, NULL) == 0, "mount proc");
	check(mount("sysfs", "/sys", "sysfs", 0, NULL) == 0, "mount sysfs");
#ifdef TEST_TMPFS
	test_tmpfs();
#endif
#ifdef TEST_RFKILL
	test_rfkill();
#endif
	n = sysconf(_SC_NPROCESSORS_ONLN);
	printf("SCHED_SMOKE_CPUS=%d\n", n);
	check(n > 0, "cpu count");
	fd = open("/proc/self/sched", O_RDONLY);
	check(fd >= 0, "self/sched");
	i = read(fd, buf, sizeof(buf) - 1);
	check(i > 0, "read sched");
	close(fd);
	buf[i] = 0;
	if (strstr(buf, "eevdf.deadline")) {
		char *flag = strstr(buf, "eevdf.delay_dequeue");
		int delay;

		check(flag && sscanf(flag, "eevdf.delay_dequeue : %d", &delay) == 1 &&
		      (delay == 0 || delay == 1), "delay mode");
		printf("SCHED_SMOKE_ENGINE=%s\n", delay ? "eevdf" : "eevdf-nodefer");
	} else {
		puts("SCHED_SMOKE_ENGINE=cfs");
	}

#ifdef EXPECT_BORE
	unsigned long long base_slice = check_bore_boot(n);
#endif
#ifdef TEST_BORE_LIVE
	test_live_switch(n);
#ifdef TEST_BORE_STRESS
	test_live_pi(n);
	test_live_stress(n);
#endif
#endif
#ifdef TEST_BORE_OFF
	test_bore_off();
#elif defined(TEST_BORE)
	test_bore();
	test_bore_wait_extra();
#endif
	check(mount("none", "/cg", "cgroup2", 0, NULL) == 0, "mount cpu cgroup");
	write_file("/cg/cgroup.subtree_control", "+cpu");
	check(mkdir("/cg/test", 0755) == 0, "mkdir test");
	write_file("/cg/test/cpu.weight", "75");
#ifdef TEST_BORE_GROUPS
	test_live_groups(n);
	test_live_queue(n);
	check(live_verify_ctl(n, 30), "BORE group and queue final mode");
#endif
#ifdef TEST_BORE_TIMING
	test_live_timing(n);
	check(live_verify_ctl(n, n == 1 ? 14 : 26), "BORE timing final mode");
#endif
#ifdef TEST_HOTPLUG
	test_hotplug(n);
#endif
#ifdef TEST_BORE_CROSS
	test_live_cross(n);
	test_live_long(n);
	check(live_verify_ctl(n, 1022), "BORE cross final mode");
#endif
	puts("SCHED_SMOKE_GROUP_READY");
	for (i = 0; i < 12; i++) {
		pid_t p = fork();
		check(p >= 0, "fork");
		if (p == 0) {
			volatile unsigned long v = 1;
			cpu_set_t cpus;

			if (i & 1)
				write_file("/cg/test/cgroup.procs", "0");
			if (setpriority(PRIO_PROCESS, 0, i % 7))
				_exit(10);
			for (j = 0; j < 320; j++) {
				if (!(j % 10)) {
					CPU_ZERO(&cpus);
					CPU_SET((i + j / 10) % n, &cpus);
					if (sched_setaffinity(0, sizeof(cpus), &cpus))
						_exit(11);
				}
				for (int k = 0; k < 60000; k++)
					v = v * 1664525UL + 1013904223UL;
				if (j % 3)
					usleep(500 + i * 50);
				else
					sched_yield();
			}
			_exit(0);
		}
	}
	exercise_sleepers(n);
	for (i = 0; i < 12; i++) {
		check(wait(&status) > 0, "wait");
		check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "worker");
	}
	check(rmdir("/cg/test") == 0, "rmdir test");
	puts("SCHED_SMOKE_WORKERS=12");
#ifdef EXPECT_BORE
	check(check_bore_boot(n) == base_slice, "BORE base slice changed");
	printf("BORE_BOOT enabled=%d generation=0 sysctl_mode=0444 delay_dequeue=1 base_slice_ns=%llu\n",
	       EXPECT_BORE, base_slice);
#endif
	stop(1);
}
