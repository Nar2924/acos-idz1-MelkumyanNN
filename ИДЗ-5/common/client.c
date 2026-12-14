#include "client.h"
#include "net.h"
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t stopped;
static void stop_client(int sig) {
    (void)sig;
    stopped = 1;
}

// Пока не пришёл ответ с нужным номером, повторяем исходную датаграмму.
static char *exchange_packet(int fd, unsigned long long session, unsigned long long seq,
                             const char *command, char *reply) {
    char packet[256], header[64];
    int len = snprintf(packet, sizeof(packet), "%llu %llu %s", session, seq, command);
    int prefix = snprintf(header, sizeof(header), "%llu %llu\n", session, seq);
    if (len <= 0 || (size_t)len >= sizeof(packet) || prefix <= 0 ||
        (size_t)prefix >= sizeof(header))
        return NULL;
    int64_t deadline = monotonic_ms() + SESSION_MS;
    while (!stopped && monotonic_ms() < deadline) {
        if (send(fd, packet, (size_t)len, 0) < 0 && errno != EINTR)
            break;
        // Копии старых ответов пропускаем, не посылая каждый раз новый запрос.
        int64_t retry_at = monotonic_ms() + 150;
        struct pollfd p = {fd, POLLIN, 0};
        while (!stopped) {
            int64_t wait = retry_at - monotonic_ms();
            if (wait <= 0 || poll(&p, 1, (int)wait) <= 0)
                break;
            if (!(p.revents & POLLIN))
                return NULL;
            ssize_t n = recv(fd, reply, PACKET + 1, 0);
            if (n < 0)
                return NULL;
            if (n >= prefix && n <= PACKET && !memcmp(reply, header, (size_t)prefix)) {
                reply[n] = 0;
                return reply + prefix;
            }
        }
    }
    return NULL;
}

int run_client(const char *ip, const char *port, const char *registration, bool gardener) {
    struct sigaction action = {.sa_handler = stop_client};
    sigemptyset(&action.sa_mask);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);
    setvbuf(stdout, NULL, _IOLBF, 0);
    int fd = udp_connect(ip, port);
    if (fd < 0) {
        perror("UDP connect");
        return EXIT_FAILURE;
    }
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    unsigned long long session =
        ((unsigned long long)getpid() << 32) | (unsigned long long)now.tv_nsec;
    unsigned long long seq = 1;
    char command[MAX_COMMAND], reply[PACKET + 1];
    snprintf(command, sizeof(command), "%s", registration);
    int result = EXIT_FAILURE;
    // Список вариантов может занимать несколько пакетов.
    int best = -1, version = 0;
    double driest = 0;
    while (!stopped) {
        char *data = exchange_packet(fd, session, seq++, command, reply);
        if (!data) {
            if (!stopped)
                fputs("Нет ответа от UDP-сервера.\n", stderr);
            break;
        }
        strcpy(command, "POLL");
        if (!*data)
            poll(NULL, 0, 50);
        for (char *line = strtok(data, "\n"); line; line = strtok(NULL, "\n")) {
            int id, cycles;
            double moisture;
            if (gardener && sscanf(line, "OPTION flower=%d moisture=%lf cycles=%d", &id, &moisture,
                                   &cycles) == 3) {
                if (best < 0 || moisture < driest) {
                    best = id;
                    version = cycles;
                    driest = moisture;
                }
            } else if (gardener && !strcmp(line, "OPTIONS_END") && best >= 0) {
                printf("SELECT flower=%d moisture=%.3f\n", best, driest);
                snprintf(command, sizeof(command), "SELECT %d %d", best, version);
                best = -1;
            } else {
                puts(line);
                if (!strncmp(line, "ERROR ", 6))
                    goto done;
                if (!strncmp(line, "END ", 4)) {
                    if (!strstr(line, "reason=server_error"))
                        result = EXIT_SUCCESS;
                    goto done;
                }
            }
        }
    }
done:
    snprintf(command, sizeof(command), "%llu %llu BYE", session, seq);
    send(fd, command, strlen(command), 0);
    close(fd);
    return stopped ? EXIT_SUCCESS : result;
}
