#include "net.h"
#include <fcntl.h>

#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

bool parse_integer(const char *text, long min, long max, long *value) {
    char *end;
    errno = 0;
    long n = strtol(text, &end, 10);
    if (errno || end == text || *end || n < min || n > max) {
        return false;
    }
    *value = n;
    return true;
}

bool parse_real(const char *text, double *value) {
    char *end;
    errno = 0;
    double n = strtod(text, &end);
    if (errno || end == text || *end || !isfinite(n) || fabs(n) > 1e9) {
        return false;
    }
    *value = n;
    return true;
}

static int open_udp_socket(const char *ip, const char *port, struct sockaddr_in *address) {
    long number;
    *address = (struct sockaddr_in){.sin_family = AF_INET};
    if (!parse_integer(port, 1, 65535, &number) ||
        inet_pton(AF_INET, ip, &address->sin_addr) != 1) {
        errno = EINVAL;
        return -1;
    }
    address->sin_port = htons((uint16_t)number);
    return socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
}

static int close_on_error(int fd) {
    int error = errno;
    close(fd);
    errno = error;
    return -1;
}

int udp_bind(const char *ip, const char *port) {
    struct sockaddr_in address;
    int fd = open_udp_socket(ip, port, &address);
    if (fd < 0) {
        return -1;
    }

    if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0 ||
        bind(fd, (struct sockaddr *)&address, sizeof(address)) < 0) {
        return close_on_error(fd);
    }
    return fd;
}

int udp_connect(const char *ip, const char *port) {
    struct sockaddr_in address;
    int fd = open_udp_socket(ip, port, &address);
    if (fd < 0) {
        return -1;
    }
    if (connect(fd, (struct sockaddr *)&address, sizeof(address)) < 0) {
        return close_on_error(fd);
    }
    return fd;
}

int64_t monotonic_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}
