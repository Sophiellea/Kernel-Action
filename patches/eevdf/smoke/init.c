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
#ifdef TEST_RFKILL
#include <sys/syscall.h>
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
/* Cross-build compatibility test. No flags or module checks are changed. */
static void test_rfkill(void)
{
	int fd = open("/rfkill.ko", O_RDONLY | O_CLOEXEC);
	int rc, saved;

	check(fd >= 0, "open AOSP reference module");
	errno = 0;
	rc = syscall(SYS_finit_module, fd, "", 0);
	saved = errno;
	close(fd);
	printf("OTHER_BUILD_RFKILL_LOAD rc=%d errno=%d\n", rc, saved);
	check(rc < 0 && saved == EACCES, "expect protected export refusal");
	check(access("/sys/module/rfkill", F_OK) < 0 && errno == ENOENT,
	      "unexpected rfkill module");
	puts("OTHER_BUILD_RFKILL_REJECTION_REPRODUCED");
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

	check(mount("none", "/cg", "cgroup2", 0, NULL) == 0, "mount cpu cgroup");
	write_file("/cg/cgroup.subtree_control", "+cpu");
	check(mkdir("/cg/test", 0755) == 0, "mkdir test");
	write_file("/cg/test/cpu.weight", "75");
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
	stop(1);
}
