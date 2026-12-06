/*
 * runall -- every Android NDK test of Android/tests in one boot: each is
 * started (fork + execv), waited for, and its exit status reported.
 *
 *   runall.elf            -> "runall: N/N tests exited 0"
 */
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

static const char* tests[] = {"/abitest.elf", "/dyntest.elf", "/sigtest.elf", "/proctest.elf",
							  "/bindtest.elf", "/shmtest.elf", "/smtest.elf", "/memtest.elf"};

int main(void) {
	int n = (int)(sizeof(tests) / sizeof(tests[0])), good = 0;
	for (int i = 0; i < n; i++) {
		printf("runall: == %s\n", tests[i]);
		fflush(stdout);
		pid_t pid = fork();
		if (pid == 0) {
			char* argv[] = {(char*)tests[i], NULL};
			execv(tests[i], argv);
			_exit(127);
		}
		int st = 0;
		waitpid(pid, &st, 0);
		int ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
		good += ok;
		if (WIFEXITED(st))
			printf("runall: %s exit %d\n", tests[i], WEXITSTATUS(st));
		else
			printf("runall: %s killed by signal %d\n", tests[i], WIFSIGNALED(st) ? WTERMSIG(st) : -1);
		fflush(stdout);
	}
	printf("runall: %d/%d tests exited 0\n", good, n);
	return good == n ? 0 : 1;
}
