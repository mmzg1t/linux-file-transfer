#ifndef COMMON_H
#define COMMON_H

#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>

#define MAX_FILE_SIZE (64U * 1024U * 1024U)
#define CHUNK_SIZE 4096
#define MAX_FILENAME_SIZE 255U
#define PROTOCOL_MAGIC "LFT2"
#define PROTOCOL_MAGIC_SIZE 4U
#define DEFAULT_TIMEOUT_SECONDS 10

/* One-byte responses. OK means READY in phase 1 and SAVED in phase 2. */
enum transfer_status {
    TRANSFER_OK = 0,
    TRANSFER_INVALID_NAME = 1,
    TRANSFER_EXISTS = 2,
    TRANSFER_TOO_LARGE = 3,
    TRANSFER_IO_ERROR = 4,
    TRANSFER_PROTOCOL_ERROR = 5,
    TRANSFER_TIMEOUT = 6
};

/* transferred records this call's progress, including on failure. */
struct io_context {
    int fd;
    int timeout_ms;
    size_t transferred;
};

/* 0 = success, -1 = failure. Inactivity timeout sets errno=ETIMEDOUT. */
int send_all(struct io_context *io, const void *buffer, size_t length);
int recv_exact(struct io_context *io, void *buffer, size_t length);
int connect_with_timeout(int fd, const struct sockaddr *address, socklen_t address_length,
                         int timeout_ms);
int64_t monotonic_ms(void);
int parse_port(const char *text, uint16_t *port);
int parse_timeout(const char *text, int *seconds);

/* Logs always reach stderr; path also appends a copy to a file. */
int log_open(const char *path);
void log_close(void);
void log_message(const char *level, const char *role, const char *format, ...);
const char *io_error_text(int error);

/* length excludes the terminating NUL. Returns 1 for a valid basename. */
int valid_filename(const char *name, size_t length);
const char *transfer_status_message(uint8_t status);

#endif
