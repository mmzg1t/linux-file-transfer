#include "common.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

static FILE *log_stream;

int log_open(const char *path)
{
    if (!path) return 0;
    log_stream = fopen(path, "a");
    if (!log_stream) return -1;
    setvbuf(log_stream, NULL, _IOLBF, 0);
    return 0;
}

void log_close(void)
{
    if (log_stream) {
        if (fclose(log_stream) != 0) perror("close log");
        log_stream = NULL;
    }
}

void log_message(const char *level, const char *role, const char *format, ...)
{
    /* Logging must not destroy the error from the operation being reported. */
    int saved_errno = errno;
    time_t now = time(NULL);
    struct tm local;
    char timestamp[32] = "unknown-time";
    if (localtime_r(&now, &local))
        strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S%z", &local);
    va_list args;
    va_start(args, format);
    FILE *streams[2] = {stderr, log_stream};
    for (int i = 0; i < (log_stream ? 2 : 1); ++i) {
        FILE *stream = streams[i];
        fprintf(stream, "[%s] %-5s %-6s ", timestamp, level, role);
        va_list copy;
        va_copy(copy, args);
        vfprintf(stream, format, copy);
        va_end(copy);
        fputc('\n', stream);
        fflush(stream);
    }
    va_end(args);
    errno = saved_errno;
}

int64_t monotonic_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0) return -1;
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* EINTR and readiness notifications never restart the deadline. */
static int wait_socket(int fd, short events, int64_t deadline)
{
    for (;;) {
        int64_t now = monotonic_ms();
        if (now < 0) return -1;
        if (now >= deadline) { errno = ETIMEDOUT; return -1; }
        struct pollfd item = { .fd = fd, .events = events };
        int n = poll(&item, 1, (int)(deadline - now));
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) { errno = ETIMEDOUT; return -1; }
        if (item.revents & POLLNVAL) { errno = EBADF; return -1; }
        /* HUP may coexist with unread data. Let recv/send report the result. */
        if (item.revents & (events | POLLERR | POLLHUP)) return 0;
    }
}

static int transfer(struct io_context *io, void *buffer, size_t length, int sending)
{
    unsigned char *p = buffer;
    io->transferred = 0;
    if (io->timeout_ms <= 0) { errno = EINVAL; return -1; }
    int64_t now = monotonic_ms();
    if (now < 0) return -1;
    int64_t deadline = now + io->timeout_ms;
    while (io->transferred < length) {
        now = monotonic_ms();
        if (now < 0) return -1;
        if (now >= deadline) { errno = ETIMEDOUT; return -1; }
        ssize_t n;
        if (sending)
            n = send(io->fd, p + io->transferred, length - io->transferred,
                     MSG_NOSIGNAL | MSG_DONTWAIT);
        else
            n = recv(io->fd, p + io->transferred, length - io->transferred,
                     MSG_DONTWAIT);
        if (n > 0) {
            io->transferred += (size_t)n;
            now = monotonic_ms();
            if (now < 0) return -1;
            deadline = now + io->timeout_ms; /* Only byte progress resets idle time. */
        } else if (n == 0) {
            errno = sending ? EPIPE : ECONNRESET;
            return -1;
        } else {
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) return -1;
            if (wait_socket(io->fd, sending ? POLLOUT : POLLIN, deadline) < 0)
                return -1;
        }
    }
    return 0;
}

int send_all(struct io_context *io, const void *buffer, size_t length)
{
    return transfer(io, (void *)buffer, length, 1);
}

int recv_exact(struct io_context *io, void *buffer, size_t length)
{
    return transfer(io, buffer, length, 0);
}

int connect_with_timeout(int fd, const struct sockaddr *address, socklen_t address_length,
                         int timeout_ms)
{
    if (timeout_ms <= 0) { errno = EINVAL; return -1; }
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) return -1;
    int64_t start = monotonic_ms();
    int result = -1;
    if (start < 0) goto restore;
    result = connect(fd, address, address_length);
    if (result < 0 && (errno == EINPROGRESS || errno == EINTR)) {
        result = wait_socket(fd, POLLOUT, start + timeout_ms);
        if (result == 0) {
            int error = 0;
            socklen_t size = sizeof(error);
            result = getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size);
            if (result == 0 && error != 0) { errno = error; result = -1; }
        }
    }
restore:
    {
        int saved_errno = errno;
        int restored = fcntl(fd, F_SETFL, flags);
        if (result == 0 && restored < 0) return -1;
        errno = saved_errno;
        return result;
    }
}

static int parse_number(const char *text, long maximum, long *value)
{
    char *end;
    if (!text || text[0] < '0' || text[0] > '9') return -1;
    errno = 0;
    long number = strtol(text, &end, 10);
    if (errno || *end != '\0' || number < 1 || number > maximum) return -1;
    *value = number;
    return 0;
}

int parse_port(const char *text, uint16_t *port)
{
    long value;
    if (parse_number(text, 65535, &value) < 0) return -1;
    *port = (uint16_t)value;
    return 0;
}

int parse_timeout(const char *text, int *seconds)
{
    long value;
    if (parse_number(text, 3600, &value) < 0) return -1;
    *seconds = (int)value;
    return 0;
}

int valid_filename(const char *name, size_t length)
{
    if (length == 0 || length > MAX_FILENAME_SIZE) return 0;
    if ((length == 1 && name[0] == '.') ||
        (length == 2 && name[0] == '.' && name[1] == '.')) return 0;
    if (length >= 8 && memcmp(name, ".upload-", 8) == 0) return 0;
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)name[i];
        if (c < 32 || c == 127 || c == '/' || c == '\\') return 0;
    }
    return 1;
}

const char *io_error_text(int error)
{
    if (error == ETIMEDOUT) return "no network progress before timeout";
    if (error == ECONNRESET) return "peer closed early or reset the connection";
    return strerror(error);
}

const char *transfer_status_message(uint8_t status)
{
    switch (status) {
    case TRANSFER_OK: return "OK";
    case TRANSFER_INVALID_NAME: return "Invalid file name";
    case TRANSFER_EXISTS: return "File already exists";
    case TRANSFER_TOO_LARGE: return "File exceeds the 64 MiB limit";
    case TRANSFER_IO_ERROR: return "Server I/O or transfer error";
    case TRANSFER_PROTOCOL_ERROR: return "Unsupported or malformed protocol";
    case TRANSFER_TIMEOUT: return "Server receive/send timeout";
    default: return "Unknown server status";
    }
}
