#include <sys/socket.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(x) do { if (!(x)) { printf("udp-test FAIL line %d: %s errno=%d\n", __LINE__, #x, errno); ++failures; } } while (0)

static struct sockaddr_in address(const char *ip, unsigned short port) {
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    inet_pton(AF_INET, ip, &a.sin_addr);
    return a;
}
static unsigned short local_port(int fd, struct in_addr *ip) {
    struct sockaddr_in a;
    socklen_t n = sizeof(a);
    if (getsockname(fd, (struct sockaddr *)&a, &n) || n != sizeof(a)) return 0;
    if (ip) *ip = a.sin_addr;
    return ntohs(a.sin_port);
}
static int drain(int fd) {
    char buffer[64];
    int count = 0;
    while (recv(fd, buffer, sizeof(buffer), MSG_DONTWAIT) >= 0) ++count;
    return count;
}

static void dns_test(void) {
    static const unsigned char query[] = {
        0x41, 0x4c, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0,
        7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0, 0, 1, 0, 1
    };
    struct sockaddr_in server = address("10.0.2.3", 53);
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    CHECK(fd >= 0);
    CHECK(sendto(fd, query, sizeof(query), 0, (struct sockaddr *)&server,
                 sizeof(server)) == (ssize_t)sizeof(query));
    struct pollfd p = { fd, POLLIN, 0 };
    CHECK(poll(&p, 1, 5000) == 1 && (p.revents & POLLIN));
    unsigned char reply[512];
    struct sockaddr_in from;
    socklen_t n = sizeof(from);
    ssize_t got = recvfrom(fd, reply, sizeof(reply), 0, (struct sockaddr *)&from, &n);
    CHECK(got >= 12 && reply[0] == 0x41 && reply[1] == 0x4c && (reply[2] & 0x80));
    CHECK(got >= 12 && ((reply[6] << 8) | reply[7]) > 0);
    CHECK(n == sizeof(from) && from.sin_addr.s_addr == server.sin_addr.s_addr &&
          from.sin_port == htons(53));
    close(fd);
    /* Variante connectee (sondage d'adresse a la Chromium + send/recv). */
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(connect(fd, (struct sockaddr *)&server, sizeof(server)) == 0);
    CHECK(send(fd, query, sizeof(query), 0) == (ssize_t)sizeof(query));
    p.fd = fd; p.revents = 0;
    CHECK(poll(&p, 1, 5000) == 1);
    got = recv(fd, reply, sizeof(reply), 0);
    CHECK(got >= 12 && reply[0] == 0x41 && (reply[2] & 0x80));
    close(fd);
    if (!failures) printf("udp-test: DNS PASS\n");
}

int main(int argc, char **argv) {
    CHECK(socket(AF_INET, SOCK_DGRAM, IPPROTO_TCP) == -1 && errno == EPROTONOSUPPORT);
    int a = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_UDP);
    int b = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    CHECK(a >= 0 && b >= 0);
    int value = 0;
    socklen_t length = sizeof(value);
    CHECK(getsockopt(a, SOL_SOCKET, SO_TYPE, &value, &length) == 0 && value == SOCK_DGRAM);
    length = sizeof(value);
    CHECK(getsockopt(a, SOL_SOCKET, SO_RCVBUF, &value, &length) == 0 && value > 0);
    value = 1;
    CHECK(setsockopt(a, SOL_SOCKET, SO_BROADCAST, &value, sizeof(value)) == -1 &&
          errno == ENOPROTOOPT);
    struct ip_mreq group;
    memset(&group, 0, sizeof(group));
    CHECK(setsockopt(a, IPPROTO_IP, IP_ADD_MEMBERSHIP, &group, sizeof(group)) == -1 &&
          errno == ENOPROTOOPT);
    CHECK(listen(a, 1) == -1 && errno == EOPNOTSUPP);
    struct in_addr ip;
    CHECK(local_port(a, &ip) == 0 && ip.s_addr == 0);
    struct sockaddr_in peer;
    socklen_t n = sizeof(peer);
    CHECK(getpeername(a, (struct sockaddr *)&peer, &n) == -1 && errno == ENOTCONN);
    char buffer[2048];
    CHECK(recv(a, buffer, sizeof(buffer), 0) == -1 && errno == EAGAIN);
    CHECK(send(a, "x", 1, 0) == -1 && errno == EDESTADDRREQ);

    /* bind explicite/ephemere, conflits et ports reserves au noyau. */
    struct sockaddr_in any = address("0.0.0.0", 0);
    CHECK(bind(a, (struct sockaddr *)&any, sizeof(any)) == 0);
    unsigned short port_a = local_port(a, NULL);
    CHECK(port_a >= 49152);
    CHECK(bind(a, (struct sockaddr *)&any, sizeof(any)) == -1 && errno == EINVAL);
    struct sockaddr_in fixed = address("0.0.0.0", 40123);
    CHECK(bind(b, (struct sockaddr *)&fixed, sizeof(fixed)) == 0);
    CHECK(local_port(b, NULL) == 40123);
    int c = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    CHECK(bind(c, (struct sockaddr *)&fixed, sizeof(fixed)) == -1 && errno == EADDRINUSE);
    struct sockaddr_in dhcp = address("0.0.0.0", 68);
    CHECK(bind(c, (struct sockaddr *)&dhcp, sizeof(dhcp)) == -1 && errno == EADDRINUSE);
    struct sockaddr_in foreign = address("192.0.2.1", 0);
    CHECK(bind(c, (struct sockaddr *)&foreign, sizeof(foreign)) == -1 && errno == EADDRNOTAVAIL);

    /* connect() fixe le pair et l'adresse locale sans emettre de paquet. */
    struct sockaddr_in dns = address("10.0.2.3", 53);
    CHECK(connect(c, (struct sockaddr *)&dns, sizeof(dns)) == 0);
    struct in_addr own;
    unsigned short port_c = local_port(c, &own);
    CHECK(port_c != 0 && own.s_addr != 0);
    char text[INET_ADDRSTRLEN] = "?";
    inet_ntop(AF_INET, &own, text, sizeof(text));
    printf("udp-test: connected local %s:%u\n", text, port_c);
    n = sizeof(peer);
    CHECK(getpeername(c, (struct sockaddr *)&peer, &n) == 0 &&
          peer.sin_addr.s_addr == dns.sin_addr.s_addr && peer.sin_port == htons(53));
    struct sockaddr unspec;
    memset(&unspec, 0, sizeof(unspec));
    unspec.sa_family = AF_UNSPEC;
    CHECK(connect(c, &unspec, sizeof(unspec)) == 0);
    n = sizeof(peer);
    CHECK(getpeername(c, (struct sockaddr *)&peer, &n) == -1 && errno == ENOTCONN);
    CHECK(local_port(c, NULL) == port_c);

    /* Livraison locale (127/8 et adresse de l'interface) avec adresse source. */
    struct sockaddr_in to_b = address("127.0.0.1", 40123);
    CHECK(sendto(a, "hello", 5, 0, (struct sockaddr *)&to_b, sizeof(to_b)) == 5);
    struct pollfd p = { b, POLLIN | POLLOUT, 0 };
    CHECK(poll(&p, 1, 1000) == 1 && (p.revents & POLLIN) && (p.revents & POLLOUT));
    int available = 0;
    CHECK(ioctl(b, FIONREAD, &available) == 0 && available == 5);
    struct sockaddr_in from;
    n = sizeof(from);
    CHECK(recvfrom(b, buffer, sizeof(buffer), 0, (struct sockaddr *)&from, &n) == 5 &&
          !memcmp(buffer, "hello", 5));
    CHECK(n == sizeof(from) && from.sin_addr.s_addr == htonl(INADDR_LOOPBACK) &&
          ntohs(from.sin_port) == port_a);
    p.revents = 0;
    CHECK(poll(&p, 1, 0) == 1 && !(p.revents & POLLIN));
    struct sockaddr_in to_own = to_b;
    to_own.sin_addr = own;
    CHECK(sendto(a, "own", 3, 0, (struct sockaddr *)&to_own, sizeof(to_own)) == 3);
    n = sizeof(from);
    CHECK(recvfrom(b, buffer, sizeof(buffer), 0, (struct sockaddr *)&from, &n) == 3 &&
          from.sin_addr.s_addr == own.s_addr);

    /* Troncature, MSG_PEEK, MSG_TRUNC et recvmsg. */
    CHECK(sendto(a, "0123456789", 10, 0, (struct sockaddr *)&to_b, sizeof(to_b)) == 10);
    CHECK(recv(b, buffer, 4, MSG_PEEK) == 4 && !memcmp(buffer, "0123", 4));
    CHECK(recv(b, buffer, 4, MSG_PEEK | MSG_TRUNC) == 10);
    struct iovec vectors[2] = { { buffer, 3 }, { buffer + 3, 3 } };
    struct msghdr message;
    memset(&message, 0, sizeof(message));
    message.msg_name = &from; message.msg_namelen = sizeof(from);
    message.msg_iov = vectors; message.msg_iovlen = 2;
    CHECK(recvmsg(b, &message, 0) == 6 && !memcmp(buffer, "012345", 6));
    CHECK((message.msg_flags & MSG_TRUNC) && ntohs(from.sin_port) == port_a);
    CHECK(recv(b, buffer, sizeof(buffer), 0) == -1 && errno == EAGAIN);
    CHECK(sendto(a, "", 0, 0, (struct sockaddr *)&to_b, sizeof(to_b)) == 0);
    CHECK(recv(b, buffer, sizeof(buffer), 0) == 0);

    /* Socket connecte : write/read, writev en un seul datagramme, filtre du pair. */
    struct sockaddr_in to_a = address("127.0.0.1", port_a);
    CHECK(connect(b, (struct sockaddr *)&to_a, sizeof(to_a)) == 0);
    CHECK(write(b, "ping", 4) == 4);
    CHECK(read(a, buffer, sizeof(buffer)) == 4 && !memcmp(buffer, "ping", 4));
    struct iovec out[2] = { { "ab", 2 }, { "cd", 2 } };
    CHECK(writev(b, out, 2) == 4);
    CHECK(recv(a, buffer, sizeof(buffer), 0) == 4 && !memcmp(buffer, "abcd", 4));
    struct sockaddr_in to_b_any = address("127.0.0.1", 40123);
    CHECK(sendto(c, "stranger", 8, 0, (struct sockaddr *)&to_b_any, sizeof(to_b_any)) == 8);
    CHECK(recv(b, buffer, sizeof(buffer), 0) == -1 && errno == EAGAIN);
    CHECK(sendto(b, "named", 5, 0, (struct sockaddr *)&to_a, sizeof(to_a)) == 5);
    CHECK(recv(a, buffer, sizeof(buffer), 0) == 5);
    CHECK(connect(b, &unspec, sizeof(unspec)) == 0);

    /* Erreurs d'emission explicites. */
    static char big[1473];
    CHECK(sendto(a, big, sizeof(big), 0, (struct sockaddr *)&to_b, sizeof(to_b)) == -1 &&
          errno == EMSGSIZE);
    struct sockaddr_in broadcast = address("255.255.255.255", 9);
    CHECK(sendto(a, "x", 1, 0, (struct sockaddr *)&broadcast, sizeof(broadcast)) == -1 &&
          errno == EACCES);
    struct sockaddr_in gateway = address("10.0.2.2", 9);
    CHECK(sendto(a, "x", 1, 0, (struct sockaddr *)&gateway, sizeof(gateway)) == 1);

    /* File de reception bornee : les datagrammes en excedent sont perdus. */
    for (int i = 0; i < 40; ++i)
        CHECK(sendto(a, "q", 1, 0, (struct sockaddr *)&to_b, sizeof(to_b)) == 1);
    int queued = drain(b);
    CHECK(queued > 0 && queued < 40);
    printf("udp-test: bounded queue kept %d of 40\n", queued);

    /* epoll et recv bloquant reveilles par un datagramme d'un autre processus. */
    int ep = epoll_create1(0);
    struct epoll_event event = { EPOLLIN, { .fd = b } };
    CHECK(ep >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, b, &event) == 0);
    struct epoll_event ready;
    CHECK(epoll_wait(ep, &ready, 1, 0) == 0);
    CHECK(fcntl(b, F_SETFL, fcntl(b, F_GETFL) & ~O_NONBLOCK) == 0);
    pid_t child = fork();
    if (child == 0) {
        usleep(200000);
        int s = socket(AF_INET, SOCK_DGRAM, 0);
        int ok = s >= 0 && sendto(s, "wake", 4, 0, (struct sockaddr *)&to_b,
                                  sizeof(to_b)) == 4;
        _exit(ok ? 0 : 1);
    }
    CHECK(child > 0);
    CHECK(epoll_wait(ep, &ready, 1, 5000) == 1 && ready.data.fd == b);
    CHECK(recv(b, buffer, sizeof(buffer), 0) == 4 && !memcmp(buffer, "wake", 4));
    int status = -1;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    child = fork();
    if (child == 0) {
        usleep(200000);
        int s = socket(AF_INET, SOCK_DGRAM, 0);
        _exit(s >= 0 && sendto(s, "late", 4, 0, (struct sockaddr *)&to_b,
                               sizeof(to_b)) == 4 ? 0 : 1);
    }
    CHECK(recv(b, buffer, sizeof(buffer), 0) == 4 && !memcmp(buffer, "late", 4));
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    close(ep);

    /* Fermeture : le port est libere. */
    CHECK(close(b) == 0);
    int d = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(bind(d, (struct sockaddr *)&fixed, sizeof(fixed)) == 0);
    close(d); close(c); close(a);

    if (argc > 1 && !strcmp(argv[1], "--dns")) dns_test();
    printf("udp-test: %s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
