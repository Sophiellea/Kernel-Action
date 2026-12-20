// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <unistd.h>

static void finish(int ok)
{
	puts(ok ? "DRAIN_OBSERVER_PASS" : "DRAIN_OBSERVER_FAIL");
	usleep(50000);
	reboot(RB_POWER_OFF);
	for (;;)
		pause();
}

int main(void)
{
	int fd = open("/dev/ttyAMA0", O_RDWR | O_NOCTTY);
	char buf[8192];

	if (fd >= 0) {
		dup2(fd, 0);
		dup2(fd, 1);
		dup2(fd, 2);
		if (fd > 2)
			close(fd);
	}
	setbuf(stdout, NULL);
	printf("\nDRAIN_CPUS=%ld\n", sysconf(_SC_NPROCESSORS_ONLN));
	if (mount("proc", "/proc", "proc", 0, NULL))
		finish(0);
	/* sysconf may need sysfs to report all available CPUs. */
	if (mount("sysfs", "/sys", "sysfs", 0, NULL))
		finish(0);
	printf("DRAIN_ONLINE=%ld\n", sysconf(_SC_NPROCESSORS_ONLN));
	for (int i = 0; i < 500; i++) {
		ssize_t len;
		int done;

		fd = open("/proc/self/sched", O_RDONLY);
		if (fd < 0)
			finish(0);
		len = read(fd, buf, sizeof(buf) - 1);
		close(fd);
		if (len <= 0)
			finish(0);
		buf[len] = 0;
		done = strstr(buf, "DRAIN_DONE=1\n") != NULL;
		if (done || i == 499) {
			for (char *line = strtok(buf, "\n"); line; line = strtok(NULL, "\n"))
				if (strncmp(line, "DRAIN_", 6) == 0)
					puts(line);
			finish(done);
		}
		usleep(20000);
	}
	finish(0);
}
