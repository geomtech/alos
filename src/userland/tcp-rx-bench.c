/* tcp-rx-bench : mesure le débit de réception TCP d'un socket natif.
 * Usage : tcp-rx-bench <ip> <port> [octets]
 * Se connecte, envoie le nombre d'octets demandé en texte, lit jusqu'à EOF
 * et affiche octets, durée et débit. Côté hôte, un serveur qui renvoie ce
 * nombre d'octets suffit (QEMU user-net : 10.0.2.2). */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static long long now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int main(int argc, char **argv) {
  if (argc < 3) {
    printf("usage: tcp-rx-bench <ip> <port> [bytes]\n");
    return 2;
  }
  const char *request = argc > 3 ? argv[3] : "8388608";
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons((unsigned short)atoi(argv[2]));
  if (fd < 0 || inet_pton(AF_INET, argv[1], &addr.sin_addr) != 1) {
    printf("tcp-rx-bench: FAIL setup\n");
    return 1;
  }
  long long start = now_ms();
  if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    printf("tcp-rx-bench: FAIL connect\n");
    return 1;
  }
  long long connected = now_ms();
  char line[32];
  int length = snprintf(line, sizeof(line), "%s\n", request);
  if (write(fd, line, (size_t)length) != length) {
    printf("tcp-rx-bench: FAIL write\n");
    return 1;
  }
  static char buffer[65536];
  long long total = 0;
  for (;;) {
    ssize_t n = read(fd, buffer, sizeof(buffer));
    if (n < 0) {
      printf("tcp-rx-bench: FAIL read\n");
      return 1;
    }
    if (n == 0) break;
    total += n;
  }
  long long end = now_ms();
  close(fd);
  long long ms = end - connected > 0 ? end - connected : 1;
  printf("tcp-rx-bench: %lld bytes in %lld ms (connect %lld ms), %lld KiB/s\n",
         total, ms, connected - start, total * 1000 / 1024 / ms);
  return 0;
}
