// Manual test for following a fork from an already forked process.
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>

void RunLoop(const char* role) {
  for (int tick = 1; tick <= 60; ++tick) {
    dprintf(STDOUT_FILENO, "%s pid=%d ppid=%d tick=%d\n", role, getpid(), getppid(), tick);
    sleep(1);
  }
}

int WaitForChild(pid_t child) {
  int status;
  while (waitpid(child, &status, 0) == -1) {
    if (errno != EINTR) {
      perror("waitpid");
      return 1;
    }
  }
  return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

int main() {
  pid_t child = fork();
  if (child < 0) {
    perror("fork child");
    return 1;
  }
  if (child > 0) {
    RunLoop("parent");
    return WaitForChild(child);
  }

  pid_t grandchild = fork();
  if (grandchild < 0) {
    perror("fork grandchild");
    return 1;
  }
  if (grandchild > 0) {
    RunLoop("child");
    return WaitForChild(grandchild);
  }

  RunLoop("grandchild");
  return 0;
}
