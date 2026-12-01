/* Lance le desktop officiel puis un client, gui-demo par defaut.
 * L'hote peut ensuite capturer le scanout virtio-gpu. */
#include <stdio.h>
#include <unistd.h>

static int spawn(char *const argv[]) {
  pid_t pid = fork();
  if (pid < 0) return -1;
  if (pid == 0) {
    execve(argv[0], argv, NULL);
    perror(argv[0]);
    _exit(127);
  }
  return pid;
}

int main(int argc, char **argv) {
  char *desktop[] = {"/bin/gui", NULL};
  char *demo[] = {"/bin/gui-demo", NULL};
  char **client = argc > 1 ? argv + 1 : demo;
  if (spawn(desktop) < 0) { puts("desktop-gpu-test: FAIL spawn gui"); return 1; }
  sleep(3);
  if (spawn(client) < 0) { puts("desktop-gpu-test: FAIL spawn client"); return 1; }
  sleep(3);
  puts("desktop-gpu-test: PASS launched");
  return 0;
}
