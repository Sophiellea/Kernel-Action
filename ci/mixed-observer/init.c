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
#include "drain_stress.h"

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
	char token = 0;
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
	for (i = 0; i < 128; i++) {
		int delayed;

		check(read(ready[0], &token, 1) == 1, "ready");
		delayed = ds_sample(p);
		check(delayed >= 0, "read sleeper sched");
		samples += delayed;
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

/* Collect one complete seq_file snapshot even if it spans multiple reads. */
static void read_sched(char *buf, size_t cap)
{
	int fd = open("/proc/self/sched", O_RDONLY);
	size_t used = 0;

	check(fd >= 0, "open sched");
	for (;;) {
		ssize_t n;

		check(used + 1 < cap, "sched record too long");
		n = read(fd, buf + used, cap - used - 1);
		if (n < 0 && errno == EINTR)
			continue;
		check(n >= 0, "read sched");
		if (!n)
			break;
		used += n;
	}
	close(fd);
	check(used > 0, "empty sched");
	buf[used] = '\0';
}

static void show_counters(char *buf, const char *prefix)
{
	for (char *line = strtok(buf, "\n"); line; line = strtok(NULL, "\n"))
		if (!strncmp(line, prefix, strlen(prefix)))
			puts(line);
}

static void wait_for_probe(void)
{
	struct timespec end;
	char buf[32768];
	char *flag;
	int delay = -1;

	check(!clock_gettime(CLOCK_MONOTONIC, &end), "probe clock");
	end.tv_sec += 30;
	do {
		read_sched(buf, sizeof(buf));
		if (strstr(buf, "\nPROBE_DONE=1\n")) {
			/* Re-read after completion so earlier fields cannot be stale. */
			read_sched(buf, sizeof(buf));
			flag = strstr(buf, "eevdf.delay_dequeue");
			if (flag)
				sscanf(flag, "eevdf.delay_dequeue : %d", &delay);
			check(strstr(buf, "eevdf.deadline") && delay == 1, "EEVDF mode");
			puts("SCHED_SMOKE_ENGINE=eevdf");
			show_counters(buf, "PROBE_");
			return;
		}
		usleep(20000);
	} while (!ds_expired(&end));
	puts("PROBE_TIMEOUT");
	stop(0);
}

int main(void)
{
	int i, j, n, fd, status;
	char buf[32768];
	pid_t workers[12];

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
	check(n == 4, "cpu count");
	wait_for_probe();

	check(mount("none", "/cg", "cgroup2", 0, NULL) == 0, "mount cpu cgroup");
	write_file("/cg/cgroup.subtree_control", "+cpu");
	check(mkdir("/cg/test", 0755) == 0, "mkdir test");
	write_file("/cg/test/cpu.weight", "75");
	puts("SCHED_SMOKE_GROUP_READY");
	for (i = 0; i < 12; i++) {
		pid_t p = fork();
		check(p >= 0, "fork");
		workers[i] = p;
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
		check(waitpid(workers[i], &status, 0) == workers[i], "wait");
		check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "worker");
	}
	puts("SCHED_SMOKE_WORKERS=12");
	check(exercise_drain_stress(n), "drain stress");
	check(rmdir("/cg/test") == 0, "rmdir test");
	read_sched(buf, sizeof(buf));
	show_counters(buf, "OBS_");
	stop(1);
}
