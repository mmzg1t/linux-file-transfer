#include "common.h"
#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static int wait_for_server(struct io_context *io, const char *phase)
{
    uint8_t status;
    if (recv_exact(io, &status, sizeof(status)) < 0) {
        int error = errno;
        log_message("ERROR", "client", "phase=%s error=%s", phase, io_error_text(error));
        return -1;
    }
    if (status != TRANSFER_OK) {
        log_message("ERROR", "client", "phase=%s status=%u reason=%s",
                    phase, (unsigned)status, transfer_status_message(status));
        return -1;
    }
    return 0;
}

/* Progress is bytes accepted by the local socket, not server persistence. */
static void report_progress(const char *name, uint32_t sent, uint32_t total,
                            int64_t start, int64_t *last_report, int force)
{
    int64_t now = monotonic_ms();
    if (now < 0) return;
    if (!force && now - *last_report < 500) return;
    double seconds = (now - start) / 1000.0;
    double percent = total ? (100.0 * sent / total) : 100.0;
    double rate = seconds > 0 ? sent / (1024.0 * 1024.0 * seconds) : 0.0;
    log_message("INFO", "client",
                "phase=send file=\"%s\" sent=%u/%u progress=%.1f%% elapsed=%.2fs rate=%.2fMiB/s",
                name, (unsigned)sent, (unsigned)total, percent, seconds, rate);
    *last_report = now;
}

int main(int argc, char **argv)
{
    const char *host = NULL, *path = NULL, *log_path = NULL;
    uint16_t port = 0;
    int timeout = DEFAULT_TIMEOUT_SECONDS;
    for (int i = 1; i < argc; i += 2) {
        if (i + 1 == argc) goto usage;
        if (strcmp(argv[i], "--host") == 0) host = argv[i + 1];
        else if (strcmp(argv[i], "--file") == 0) path = argv[i + 1];
        else if (strcmp(argv[i], "--log") == 0) log_path = argv[i + 1];
        else if (strcmp(argv[i], "--port") == 0) {
            if (parse_port(argv[i + 1], &port) < 0) goto usage;
        } else if (strcmp(argv[i], "--timeout") == 0) {
            if (parse_timeout(argv[i + 1], &timeout) < 0) goto usage;
        } else goto usage;
    }
    if (!host || !path || !port) goto usage;
    if (log_open(log_path) < 0) { perror("open log"); return 1; }

    int fd = -1, result = 1;
    FILE *input = NULL;
    uint32_t sent = 0, total = 0;
    const char *phase = "validate";
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    size_t name_length = strlen(name);
    if (!valid_filename(name, name_length)) {
        log_message("ERROR", "client", "phase=validate reason=invalid-file-name");
        goto cleanup;
    }

    phase = "open-file";
    input = fopen(path, "rb");
    if (!input) {
        log_message("ERROR", "client", "phase=%s path=\"%s\" error=%s", phase, path, strerror(errno));
        goto cleanup;
    }
    struct stat st;
    if (fstat(fileno(input), &st) < 0) {
        log_message("ERROR", "client", "phase=stat error=%s", strerror(errno));
        goto cleanup;
    }
    if (!S_ISREG(st.st_mode) || st.st_size < 0 ||
        (uintmax_t)st.st_size > MAX_FILE_SIZE) {
        log_message("ERROR", "client", "phase=validate reason=expected-regular-file-up-to-64MiB");
        goto cleanup;
    }
    total = (uint32_t)st.st_size;
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        log_message("ERROR", "client", "phase=validate reason=expected-IPv4-address");
        goto cleanup;
    }

    phase = "connect";
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        log_message("ERROR", "client", "phase=socket error=%s", strerror(errno));
        goto cleanup;
    }
    log_message("INFO", "client", "phase=connect peer=%s:%u file=\"%s\" bytes=%u timeout=%ds",
                host, (unsigned)port, name, (unsigned)total, timeout);
    if (connect_with_timeout(fd, (struct sockaddr *)&addr, sizeof(addr), timeout * 1000) < 0) {
        log_message("ERROR", "client", "phase=connect error=%s", io_error_text(errno));
        goto cleanup;
    }
    struct io_context io = { .fd = fd, .timeout_ms = timeout * 1000 };
    phase = "send-metadata";
    uint16_t wire_name_length = htons((uint16_t)name_length);
    uint32_t wire_size = htonl(total);
    if (send_all(&io, PROTOCOL_MAGIC, PROTOCOL_MAGIC_SIZE) < 0 ||
        send_all(&io, &wire_name_length, sizeof(wire_name_length)) < 0 ||
        send_all(&io, &wire_size, sizeof(wire_size)) < 0 ||
        send_all(&io, name, name_length) < 0) {
        log_message("ERROR", "client", "phase=%s error=%s", phase, io_error_text(errno));
        goto cleanup;
    }
    phase = "approval";
    if (wait_for_server(&io, phase) < 0) goto cleanup;

    phase = "send";
    int64_t start = monotonic_ms();
    if (start < 0) {
        log_message("ERROR", "client", "phase=timer error=%s", strerror(errno));
        goto cleanup;
    }
    int64_t last_report = start;
    report_progress(name, 0, total, start, &last_report, 1);
    unsigned char buffer[CHUNK_SIZE];
    while (sent < total) {
        size_t want = total - sent < sizeof(buffer) ? total - sent : sizeof(buffer);
        size_t n = fread(buffer, 1, want, input);
        if (ferror(input) || n == 0) {
            log_message("ERROR", "client", "phase=read-file file=\"%s\" sent=%u/%u reason=%s",
                        name, (unsigned)sent, (unsigned)total,
                        ferror(input) ? "file read error" : "source became shorter");
            goto cleanup;
        }
        int transferred = send_all(&io, buffer, n);
        int transfer_error = errno;
        sent += (uint32_t)io.transferred;
        report_progress(name, sent, total, start, &last_report, transferred < 0 || sent == total);
        if (transferred < 0) {
            log_message("ERROR", "client", "phase=send error=%s", io_error_text(transfer_error));
            goto cleanup;
        }
    }

    phase = "confirmation";
    log_message("INFO", "client", "phase=confirmation file=\"%s\" state=awaiting-server-save", name);
    if (wait_for_server(&io, phase) < 0) goto cleanup;
    log_message("INFO", "client", "phase=complete file=\"%s\" bytes=%u state=server-confirmed",
                name, (unsigned)total);
    result = 0;

cleanup:
    if (fd >= 0 && close(fd) < 0)
        log_message("WARN", "client", "phase=close-socket error=%s", strerror(errno));
    if (input && fclose(input) != 0) {
        log_message("ERROR", "client", "phase=close-file error=%s", strerror(errno));
        result = 1;
    }
    if (result != 0)
        log_message("ERROR", "client", "phase=%s result=failed sent=%u/%u",
                    phase, (unsigned)sent, (unsigned)total);
    log_close();
    return result;

usage:
    fprintf(stderr, "Usage: %s --host IPv4 --port PORT --file PATH [--timeout SECONDS] [--log PATH]\n"
                    "Timeout: 1-3600 seconds; default: %d\n", argv[0], DEFAULT_TIMEOUT_SECONDS);
    return 1;
}
