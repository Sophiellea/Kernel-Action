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
#include <unistd.h>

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
	n = sysconf(_SC_NPROCESSORS_ONLN);
	printf("SCHED_SMOKE_CPUS=%d\n", n);
	check(n > 0, "cpu count");
	fd = open("/proc/self/sched", O_RDONLY);
	check(fd >= 0, "self/sched");
	i = read(fd, buf, sizeof(buf) - 1);
	check(i > 0, "read sched");
	close(fd);
	buf[i] = 0;
	check(strstr(buf, "eevdf.deadline") != NULL, "EEVDF marker");
	puts("SCHED_SMOKE_ENGINE=eevdf");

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
	fd = open("/proc/self/sched", O_RDONLY);
	check(fd >= 0, "read observer");
	i = read(fd, buf, sizeof(buf) - 1);
	check(i > 0, "observer");
	close(fd);
	buf[i] = 0;
	for (char *line = strtok(buf, "\n"); line; line = strtok(NULL, "\n"))
		if (!strncmp(line, "OBS_", 4))
			puts(line);
	stop(1);
}
