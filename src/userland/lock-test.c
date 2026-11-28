/* lock-test - verrous consultatifs fcntl/flock entre processus */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

extern int pipe(int[2]);
static int failures;
#define CHECK(x) do { if (!(x)) { printf("lock-test FAIL %d: %s errno=%d\n", __LINE__, #x, errno); failures++; } } while (0)

static const char *directory = "/lock-test";
static const char *path = "/lock-test/data";

static int lock_op(int fd, int command, short type, short whence, off_t start,
                   off_t length) {
    struct flock lock;
    memset(&lock, 0, sizeof(lock));
    lock.l_type = type;
    lock.l_whence = whence;
    lock.l_start = start;
    lock.l_len = length;
    return fcntl(fd, command, &lock);
}

static int set(int fd, short type, off_t start, off_t length) {
    return lock_op(fd, F_SETLK, type, SEEK_SET, start, length);
}

static int busy(int result) {
    return result == -1 && (errno == EAGAIN || errno == EACCES);
}

/* F_GETLK : retourne le type conflictuel et remplit start/len/pid. */
static int query(int fd, off_t start, off_t length, struct flock *out) {
    memset(out, 0, sizeof(*out));
    out->l_type = F_WRLCK;
    out->l_whence = SEEK_SET;
    out->l_start = start;
    out->l_len = length;
    if (fcntl(fd, F_GETLK, out) != 0) return -1;
    return out->l_type;
}

static void send_byte(int fd, char value) {
    CHECK(write(fd, &value, 1) == 1);
}

static void expect_byte(int fd, char value) {
    char received = 0;
    CHECK(read(fd, &received, 1) == 1 && received == value);
}

static int child_main(int fd, int fd2, int input, int output, int parent) {
    /* flock d'abord : fermer fd3 libere aussi les verrous fcntl du fils. */
    int fd3 = open(path, O_RDWR);
    CHECK(fd3 >= 0);
    CHECK(flock(fd3, LOCK_SH | LOCK_NB) == 0);
    CHECK(flock(fd3, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK);
    CHECK(flock(fd3, LOCK_UN) == 0);
    /* fd2 partage la description du parent : meme proprietaire flock. */
    CHECK(flock(fd2, LOCK_EX | LOCK_NB) == 0);
    CHECK(flock(fd3, LOCK_SH | LOCK_NB) == -1 && errno == EWOULDBLOCK);
    CHECK(flock(fd2, LOCK_SH) == 0);
    CHECK(flock(fd3, LOCK_SH | LOCK_NB) == 0);
    CHECK(close(fd3) == 0);

    struct flock info;
    CHECK(query(fd, 0, 10, &info) == F_WRLCK && info.l_start == 0 &&
          info.l_len == 10 && info.l_pid == parent && info.l_whence == SEEK_SET);
    CHECK(busy(set(fd, F_RDLCK, 5, 1)));
    CHECK(query(fd, 21, 1, &info) == F_RDLCK && info.l_start == 20 &&
          info.l_len == 15 && info.l_pid == parent);
    CHECK(set(fd, F_RDLCK, 20, 10) == 0);
    CHECK(busy(set(fd, F_WRLCK, 25, 1)));
    CHECK(query(fd, 70, 10, &info) == F_UNLCK);
    CHECK(query(fd, 75, 10, &info) == F_WRLCK && info.l_start == 80 &&
          info.l_len == 0);
    CHECK(query(fd, 65, 1, &info) == F_WRLCK && info.l_start == 60 &&
          info.l_len == 10);
    CHECK(lock_op(fd, F_SETLK, F_WRLCK, SEEK_END, -60, 10) == 0);
    CHECK(set(fd, F_UNLCK, 40, 10) == 0);

    send_byte(output, 'a');
    expect_byte(input, 'b');
    CHECK(query(fd, 0, 10, &info) == F_UNLCK);
    CHECK(query(fd, 80, 5, &info) == F_UNLCK);
    CHECK(set(fd, F_WRLCK, 0, 10) == 0);
    send_byte(output, 'c');
    usleep(100000);
    send_byte(output, 'u');
    CHECK(set(fd, F_UNLCK, 0, 10) == 0);

    expect_byte(input, 'd');
    usleep(100000);
    CHECK(lock_op(fd, F_SETLKW, F_WRLCK, SEEK_SET, 0, 10) == -1 &&
          errno == EDEADLK);
    CHECK(set(fd, F_UNLCK, 20, 10) == 0);
    CHECK(set(fd, F_WRLCK, 40, 5) == 0);
    send_byte(output, 'e');
    expect_byte(input, 'f');
    /* Sortie sans deverrouillage : le noyau doit liberer [40,45). */
    return failures ? 1 : 0;
}

/* 9 rondes x 8 attentes depassent les 64 emplacements noyau : une fuite
 * d'emplacement apres terminaison ferait echouer une ronde avec ENOLCK. */
#define WAIT_ROUNDS 9
#define WAIT_THREADS 8

struct waiter_arg { int fd, ready, done, use_flock; };

static void group_exit(int status) {
    syscall1(SYS_EXIT_GROUP, status);
    __builtin_unreachable();
}

static int silent(int fd) {
    char value;
    CHECK(fcntl(fd, F_SETFL, O_NONBLOCK) == 0);
    int quiet = read(fd, &value, 1) != 1;
    CHECK(fcntl(fd, F_SETFL, 0) == 0);
    return quiet;
}

static void *blocked_waiter(void *argument) {
    struct waiter_arg *arg = argument;
    char value = 'w';
    write(arg->ready, &value, 1);
    int result = arg->use_flock
        ? flock(arg->fd, LOCK_EX)
        : lock_op(arg->fd, F_SETLKW, F_WRLCK, SEEK_SET, 0, 10);
    /* Seul exit_group doit terminer ce thread : tout retour est une erreur. */
    value = result == 0 ? 'R' : 'E';
    write(arg->done, &value, 1);
    return NULL;
}

static void killed_waiters_child(int use_flock, int input, int output,
                                 int done) {
    int fd = open(path, O_RDWR);
    int ready[2];
    if (fd < 0 || pipe(ready) != 0 || set(fd, F_WRLCK, 50, 10) != 0)
        group_exit(2);
    struct waiter_arg arg = { fd, ready[1], done, use_flock };
    pthread_t threads[WAIT_THREADS];
    for (int i = 0; i < WAIT_THREADS; ++i)
        if (pthread_create(&threads[i], NULL, blocked_waiter, &arg) != 0)
            group_exit(3);
    for (int i = 0; i < WAIT_THREADS; ++i) {
        char value;
        if (read(ready[0], &value, 1) != 1) group_exit(4);
    }
    usleep(100000);
    char value = 'k';
    if (write(output, &value, 1) != 1 || read(input, &value, 1) != 1)
        group_exit(5);
    group_exit(0);
}

/* exit_group pendant F_SETLKW/flock bloquants : les threads ne reviennent
 * jamais en espace utilisateur, les verrous du processus sont liberes et les
 * emplacements d'attente sont recycles. */
static void killed_waiter_rounds(int fd, int shared) {
    CHECK(set(fd, F_WRLCK, 0, 10) == 0);
    CHECK(flock(shared, LOCK_EX | LOCK_NB) == 0);
    for (int round = 0; round < WAIT_ROUNDS; ++round) {
        int use_flock = round & 1;
        int to_child[2], to_parent[2], done[2];
        CHECK(pipe(to_child) == 0 && pipe(to_parent) == 0 && pipe(done) == 0);
        int child = fork();
        CHECK(child >= 0);
        if (child == 0) {
            close(to_child[1]);
            close(to_parent[0]);
            close(done[0]);
            killed_waiters_child(use_flock, to_child[0], to_parent[1], done[1]);
        }
        close(to_child[0]);
        close(to_parent[1]);
        close(done[1]);
        expect_byte(to_parent[0], 'k');
        struct flock info;
        CHECK(query(fd, 50, 10, &info) == F_WRLCK && info.l_pid == child);
        /* Les attentes du fils sur [0,10) sont visibles : cycle detecte. Sans
         * attente reelle, F_SETLKW bloquerait : ne pas suspendre la suite. */
        int waiting = silent(done[0]);
        CHECK(waiting);
        if (!use_flock && waiting)
            CHECK(lock_op(fd, F_SETLKW, F_WRLCK, SEEK_SET, 50, 10) == -1 &&
                  errno == EDEADLK);
        send_byte(to_child[1], 'x');
        int status = -1;
        CHECK(waitpid(child, &status, 0) == child && status == 0);
        CHECK(silent(done[0]));
        CHECK(query(fd, 50, 10, &info) == F_UNLCK);
        close(to_child[1]);
        close(to_parent[0]);
        close(done[0]);
    }
    CHECK(flock(shared, LOCK_UN) == 0);
}

/* Apres les rondes, un F_SETLKW est encore accepte et reveille par F_UNLCK. */
static void fcntl_wakeup_after_kills(int fd) {
    int to_child[2], to_parent[2];
    CHECK(pipe(to_child) == 0 && pipe(to_parent) == 0);
    int child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        close(to_child[1]);
        close(to_parent[0]);
        send_byte(to_parent[1], 'w');
        int result = lock_op(fd, F_SETLKW, F_WRLCK, SEEK_SET, 0, 10);
        send_byte(to_parent[1], result == 0 ? 'R' : 'E');
        expect_byte(to_child[0], 'x');
        _exit(failures ? 1 : 0);
    }
    close(to_child[0]);
    close(to_parent[1]);
    expect_byte(to_parent[0], 'w');
    usleep(100000);
    CHECK(silent(to_parent[0]));
    CHECK(set(fd, F_UNLCK, 0, 10) == 0);
    expect_byte(to_parent[0], 'R');
    struct flock info;
    CHECK(query(fd, 0, 10, &info) == F_WRLCK && info.l_pid == child);
    send_byte(to_child[1], 'x');
    int status = -1;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    CHECK(query(fd, 0, 10, &info) == F_UNLCK);
    close(to_child[1]);
    close(to_parent[0]);
}

/* flock bloquant : conversion SH->EX reveillee par LOCK_UN, puis attente du
 * parent reveillee par la sortie du detenteur. */
static void flock_blocking(int shared) {
    CHECK(flock(shared, LOCK_SH) == 0);
    int to_child[2], to_parent[2];
    CHECK(pipe(to_child) == 0 && pipe(to_parent) == 0);
    int child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        close(to_child[1]);
        close(to_parent[0]);
        int own = open(path, O_RDWR);
        CHECK(own >= 0);
        CHECK(flock(own, LOCK_SH | LOCK_NB) == 0);
        send_byte(to_parent[1], 'w');
        int result = flock(own, LOCK_EX);
        send_byte(to_parent[1], result == 0 ? 'R' : 'E');
        expect_byte(to_child[0], 'x');
        usleep(100000);
        _exit(failures ? 1 : 0); /* Sortie avec LOCK_EX detenu. */
    }
    close(to_child[0]);
    close(to_parent[1]);
    expect_byte(to_parent[0], 'w');
    usleep(100000);
    CHECK(silent(to_parent[0]));
    CHECK(flock(shared, LOCK_UN) == 0);
    expect_byte(to_parent[0], 'R');
    CHECK(flock(shared, LOCK_SH | LOCK_NB) == -1 && errno == EWOULDBLOCK);
    send_byte(to_child[1], 'x');
    CHECK(flock(shared, LOCK_EX) == 0);
    int status = -1;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    CHECK(flock(shared, LOCK_UN) == 0);
    close(to_child[1]);
    close(to_parent[0]);
}

int main(void) {
    if (mkdir(directory, 0755) != 0) CHECK(errno == EEXIST);
    unlink(path);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0);
    char bytes[100];
    memset(bytes, 'l', sizeof(bytes));
    CHECK(write(fd, bytes, sizeof(bytes)) == (int)sizeof(bytes));

    int reader = open(path, O_RDONLY);
    CHECK(reader >= 0);
    CHECK(set(reader, F_WRLCK, 0, 1) == -1 && errno == EBADF);
    CHECK(set(fd, 42, 0, 1) == -1 && errno == EINVAL);
    CHECK(lock_op(fd, F_SETLK, F_RDLCK, SEEK_SET, -1, 1) == -1 && errno == EINVAL);
    struct flock info;
    info.l_type = F_UNLCK; info.l_whence = SEEK_SET; info.l_start = 0; info.l_len = 0;
    CHECK(fcntl(fd, F_GETLK, &info) == -1 && errno == EINVAL);
    CHECK(close(reader) == 0);

    CHECK(set(fd, F_WRLCK, 0, 10) == 0);
    CHECK(set(fd, F_RDLCK, 20, 10) == 0);
    CHECK(set(fd, F_RDLCK, 30, 5) == 0);
    CHECK(lock_op(fd, F_SETLK, F_WRLCK, SEEK_END, -40, 0) == 0);
    /* Longueur negative : [70,80) est retire de [60,EOF). */
    CHECK(lock_op(fd, F_SETLK, F_UNLCK, SEEK_SET, 80, -10) == 0);
    CHECK(query(fd, 0, 0, &info) == F_UNLCK);
    int fd2 = open(path, O_RDWR);
    CHECK(fd2 >= 0);
    CHECK(flock(fd2, LOCK_SH) == 0);

    int to_child[2], to_parent[2];
    CHECK(pipe(to_child) == 0 && pipe(to_parent) == 0);
    int parent = getpid();
    int child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        close(to_child[1]);
        close(to_parent[0]);
        _exit(child_main(fd, fd2, to_child[0], to_parent[1], parent));
    }
    close(to_child[0]);
    close(to_parent[1]);

    expect_byte(to_parent[0], 'a');
    /* Fermer n'importe quel descripteur de l'inode libere les verrous fcntl. */
    int other = open(path, O_RDONLY);
    CHECK(other >= 0 && close(other) == 0);
    send_byte(to_child[1], 'b');

    expect_byte(to_parent[0], 'c');
    CHECK(busy(set(fd, F_WRLCK, 0, 10)));
    CHECK(query(fd, 0, 10, &info) == F_WRLCK && info.l_pid == child);
    CHECK(lock_op(fd, F_SETLKW, F_WRLCK, SEEK_SET, 0, 10) == 0);
    CHECK(fcntl(to_parent[0], F_SETFL, O_NONBLOCK) == 0);
    expect_byte(to_parent[0], 'u');
    CHECK(fcntl(to_parent[0], F_SETFL, 0) == 0);

    send_byte(to_child[1], 'd');
    /* Le fils detient [20,30) en lecture et demandera [0,10) : cycle. */
    CHECK(lock_op(fd, F_SETLKW, F_WRLCK, SEEK_SET, 20, 10) == 0);
    expect_byte(to_parent[0], 'e');
    CHECK(query(fd, 40, 5, &info) == F_WRLCK && info.l_pid == child);
    send_byte(to_child[1], 'f');
    int status = -1;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    CHECK(query(fd, 40, 5, &info) == F_UNLCK);

    CHECK(flock(fd2, LOCK_UN) == 0);
    CHECK(close(fd2) == 0);
    CHECK(close(fd) == 0);

    fd = open(path, O_RDWR);
    int shared = open(path, O_RDWR);
    CHECK(fd >= 0 && shared >= 0);
    killed_waiter_rounds(fd, shared);
    fcntl_wakeup_after_kills(fd);
    flock_blocking(shared);
    CHECK(close(shared) == 0);
    CHECK(close(fd) == 0);
    CHECK(unlink(path) == 0);
    CHECK(rmdir(directory) == 0);
    printf("lock-test: %s\n", failures ? "FAILED" : "PASS");
    return failures ? 1 : 0;
}
