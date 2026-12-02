#include "common.h"
#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static uint8_t network_status(void)
{
    return errno == ETIMEDOUT ? TRANSFER_TIMEOUT : TRANSFER_IO_ERROR;
}

static uint8_t receive_file(struct io_context *io, const char *peer)
{
    uint8_t result = TRANSFER_IO_ERROR;
    const char *phase = "metadata";
    char name[MAX_FILENAME_SIZE + 1] = "(unknown)";
    char temporary[] = ".upload-XXXXXX";
    int temporary_created = 0;
    FILE *output = NULL;
    uint32_t total = 0, received = 0, written = 0;
    char magic[PROTOCOL_MAGIC_SIZE];
    uint16_t wire_name_length;
    uint32_t wire_size;

    if (recv_exact(io, magic, sizeof(magic)) < 0) goto network_error;
    if (memcmp(magic, PROTOCOL_MAGIC, sizeof(magic)) != 0) {
        result = TRANSFER_PROTOCOL_ERROR; goto cleanup;
    }
    if (recv_exact(io, &wire_name_length, sizeof(wire_name_length)) < 0 ||
        recv_exact(io, &wire_size, sizeof(wire_size)) < 0)
        goto network_error;
    size_t name_length = ntohs(wire_name_length);
    total = ntohl(wire_size);
    if (name_length == 0 || name_length > MAX_FILENAME_SIZE) {
        result = TRANSFER_INVALID_NAME; goto cleanup;
    }
    if (total > MAX_FILE_SIZE) { result = TRANSFER_TOO_LARGE; goto cleanup; }
    /* Validate raw bytes before copying to the log-safe, terminated name. */
    char raw_name[MAX_FILENAME_SIZE];
    if (recv_exact(io, raw_name, name_length) < 0) goto network_error;
    if (!valid_filename(raw_name, name_length)) {
        result = TRANSFER_INVALID_NAME; goto cleanup;
    }
    memcpy(name, raw_name, name_length);
    name[name_length] = '\0';

    phase = "approval";
    struct stat existing;
    if (lstat(name, &existing) == 0) { result = TRANSFER_EXISTS; goto cleanup; }
    if (errno != ENOENT) goto file_error;
    int output_fd = mkstemp(temporary);
    if (output_fd < 0) goto file_error;
    temporary_created = 1;
    output = fdopen(output_fd, "wb");
    if (!output) {
        int error = errno;
        close(output_fd);
        errno = error;
        goto file_error;
    }
    uint8_t ready = TRANSFER_OK;
    if (send_all(io, &ready, sizeof(ready)) < 0) goto network_error;
    log_message("INFO", "server", "peer=%s phase=receive file=\"%s\" expected=%u",
                peer, name, (unsigned)total);

    phase = "receive";
    unsigned char buffer[CHUNK_SIZE];
    while (received < total) {
        size_t want = total - received < sizeof(buffer) ? total - received : sizeof(buffer);
        int read_result = recv_exact(io, buffer, want);
        received += (uint32_t)io->transferred;
        if (read_result < 0) goto network_error;
        size_t n = fwrite(buffer, 1, want, output);
        written += (uint32_t)n;
        if (n != want) {
            if (errno == 0) errno = EIO;
            goto file_error;
        }
    }

    phase = "close-file";
    int close_result = fclose(output);
    output = NULL;
    if (close_result != 0) goto file_error;
    phase = "publish";
    if (link(temporary, name) < 0) {
        if (errno == EEXIST) { result = TRANSFER_EXISTS; goto cleanup; }
        goto file_error;
    }
    result = TRANSFER_OK;
    log_message("INFO", "server", "peer=%s phase=saved file=\"%s\" bytes=%u",
                peer, name, (unsigned)total);
    goto cleanup;

network_error:
    {
        int error = errno;
        result = network_status();
        log_message("ERROR", "server",
                    "peer=%s phase=%s file=\"%s\" received=%u/%u written=%u error=%s",
                    peer, phase, name, (unsigned)received, (unsigned)total,
                    (unsigned)written, io_error_text(error));
        goto cleanup;
    }
file_error:
    {
        int error = errno;
        result = TRANSFER_IO_ERROR;
        log_message("ERROR", "server",
                    "peer=%s phase=%s file=\"%s\" received=%u/%u written=%u error=%s",
                    peer, phase, name, (unsigned)received, (unsigned)total,
                    (unsigned)written, strerror(error));
    }
cleanup:
    if (output && fclose(output) != 0)
        log_message("WARN", "server", "peer=%s phase=cleanup-close error=%s", peer, strerror(errno));
    if (temporary_created && unlink(temporary) < 0)
        log_message("WARN", "server", "peer=%s phase=cleanup-unlink temp=\"%s\" error=%s",
                    peer, temporary, strerror(errno));
    if (result != TRANSFER_OK)
        log_message("WARN", "server",
                    "peer=%s phase=%s file=\"%s\" status=%u reason=%s received=%u/%u",
                    peer, phase, name, (unsigned)result, transfer_status_message(result),
                    (unsigned)received, (unsigned)total);
    return result;
}

int main(int argc, char **argv)
{
    uint16_t port = 0;
    int timeout = DEFAULT_TIMEOUT_SECONDS;
    const char *directory = NULL, *log_path = NULL;
    for (int i = 1; i < argc; i += 2) {
        if (i + 1 == argc) goto usage;
        if (strcmp(argv[i], "--dir") == 0) directory = argv[i + 1];
        else if (strcmp(argv[i], "--log") == 0) log_path = argv[i + 1];
        else if (strcmp(argv[i], "--port") == 0) {
            if (parse_port(argv[i + 1], &port) < 0) goto usage;
        } else if (strcmp(argv[i], "--timeout") == 0) {
            if (parse_timeout(argv[i + 1], &timeout) < 0) goto usage;
        } else goto usage;
    }
    if (!directory || !port) goto usage;
    if (log_open(log_path) < 0) { perror("open log"); return 1; }

    int listen_fd = -1, exit_code = 1;
    if (chdir(directory) < 0) {
        log_message("ERROR", "server", "phase=directory path=\"%s\" error=%s",
                    directory, strerror(errno));
        goto cleanup;
    }
    listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) goto startup_error;
    int reuse = 1;
    if (setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0)
        goto startup_error;
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(listen_fd, 8) < 0) goto startup_error;
    log_message("INFO", "server", "phase=listen address=0.0.0.0:%u protocol=LFT2 timeout=%ds",
                (unsigned)port, timeout);

    for (;;) {
        struct sockaddr_in remote = {0};
        socklen_t remote_length = sizeof(remote);
        int client_fd = accept(listen_fd, (struct sockaddr *)&remote, &remote_length);
        if (client_fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            log_message("ERROR", "server", "phase=accept error=%s", strerror(errno));
            goto cleanup;
        }
        char ip[INET_ADDRSTRLEN] = "(unknown)", peer[64];
        if (!inet_ntop(AF_INET, &remote.sin_addr, ip, sizeof(ip)))
            snprintf(ip, sizeof(ip), "(unknown)");
        snprintf(peer, sizeof(peer), "%s:%u", ip, (unsigned)ntohs(remote.sin_port));
        log_message("INFO", "server", "peer=%s phase=connected", peer);
        struct io_context io = { .fd = client_fd, .timeout_ms = timeout * 1000 };
        uint8_t status = receive_file(&io, peer);
        if (send_all(&io, &status, sizeof(status)) < 0)
            log_message("WARN", "server", "peer=%s phase=reply status=%u error=%s",
                        peer, (unsigned)status, io_error_text(errno));
        else
            log_message("INFO", "server", "peer=%s phase=reply status=%u", peer, (unsigned)status);
        if (close(client_fd) < 0)
            log_message("WARN", "server", "peer=%s phase=close error=%s", peer, strerror(errno));
    }

startup_error:
    log_message("ERROR", "server", "phase=startup port=%u error=%s", (unsigned)port, strerror(errno));
cleanup:
    if (listen_fd >= 0 && close(listen_fd) < 0)
        log_message("WARN", "server", "phase=close-listener error=%s", strerror(errno));
    log_close();
    return exit_code;

usage:
    fprintf(stderr, "Usage: %s --port PORT --dir PATH [--timeout SECONDS] [--log PATH]\n"
                    "Timeout: 1-3600 seconds; default: %d\n", argv[0], DEFAULT_TIMEOUT_SECONDS);
    return 1;
}
