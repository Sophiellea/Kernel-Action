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
	printf("SCHED_SMOKE_ENGINE=%s\n", strstr(buf, "eevdf.deadline") ? "eevdf" : "cfs");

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
	for (i = 0; i < 12; i++) {
		check(wait(&status) > 0, "wait");
		check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "worker");
	}
	check(rmdir("/cg/test") == 0, "rmdir test");
	puts("SCHED_SMOKE_WORKERS=12");
	stop(1);
}
