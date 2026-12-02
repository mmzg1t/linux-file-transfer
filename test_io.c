#include "common.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "FAIL line %d: %s (errno=%d)\n", __LINE__, #condition, errno); \
    return 1; } } while (0)

static void tick(int number) { (void)number; }

int main(void)
{
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    struct io_context io = { .fd = pair[0], .timeout_ms = 150 };
    unsigned char buffer[65536] = {0};
    int64_t start = monotonic_ms();
    CHECK(recv_exact(&io, buffer, 1) == -1 && errno == ETIMEDOUT);
    CHECK(io.transferred == 0 && monotonic_ms() - start >= 100);
    puts("PASS: receiver inactivity timeout");

    int capacity = 4096;
    CHECK(setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &capacity, sizeof(capacity)) == 0);
    CHECK(send_all(&io, buffer, sizeof(buffer)) == -1 && errno == ETIMEDOUT);
    CHECK(io.transferred > 0 && io.transferred < sizeof(buffer));
    close(pair[0]); close(pair[1]);
    puts("PASS: stalled sender timeout preserves partial byte count");

    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    io.fd = pair[0];
    struct sigaction action = {0};
    action.sa_handler = tick;
    sigemptyset(&action.sa_mask);
    CHECK(sigaction(SIGALRM, &action, NULL) == 0);
    struct itimerval timer = { .it_interval = {0, 10000}, .it_value = {0, 10000} };
    CHECK(setitimer(ITIMER_REAL, &timer, NULL) == 0);
    start = monotonic_ms();
    int outcome = recv_exact(&io, buffer, 1);
    int error = errno;
    timer.it_interval.tv_usec = timer.it_value.tv_usec = 0;
    CHECK(setitimer(ITIMER_REAL, &timer, NULL) == 0);
    CHECK(outcome == -1 && error == ETIMEDOUT && monotonic_ms() - start < 1000);
    close(pair[0]); close(pair[1]);
    puts("PASS: repeated EINTR does not reset the timeout");

    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    io.fd = pair[0]; io.timeout_ms = 400;
    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        close(pair[0]);
        struct timespec delay = {0, 150000000};
        for (int i = 0; i < 4; ++i) {
            nanosleep(&delay, NULL);
            if (write(pair[1], "x", 1) != 1) _exit(1);
        }
        close(pair[1]); _exit(0);
    }
    close(pair[1]);
    start = monotonic_ms();
    CHECK(recv_exact(&io, buffer, 4) == 0);
    CHECK(io.transferred == 4 && monotonic_ms() - start >= 400);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(recv_exact(&io, buffer, 1) == -1 && errno == ECONNRESET);
    close(pair[0]);
    puts("PASS: real progress extends inactivity deadline; EOF is detected");
    return 0;
}
