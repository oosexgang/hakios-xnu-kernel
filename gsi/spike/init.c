/* PID 1 of the QEMU test: runs the spike and powers off. */
#include <stdio.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void)
{
	mount("proc", "/proc", "proc", 0, NULL);
	printf("init: uname says");
	fflush(stdout);
	char *runs[][5] = {
		{ "/gsi-host", "/stub", "/guest.bin", "1000", NULL },
		{ "/gsi-host", "/stub", "/guest.bin", "200000", NULL },
	};
	for (unsigned i = 0; i < sizeof runs / sizeof runs[0]; i++) {
		pid_t p = fork();
		if (p == 0) {
			execv(runs[i][0], runs[i]);
			_exit(127);
		}
		int st;
		waitpid(p, &st, 0);
		printf("init: run %u ended with %d\n", i, WIFEXITED(st) ? WEXITSTATUS(st) : -WTERMSIG(st));
	}
	fflush(stdout);
	sync();
	reboot(RB_POWER_OFF);
	return 0;
}
