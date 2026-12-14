#ifndef NET_H
#define NET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PACKET 1200
#define SESSION_MS 3000

#define MAX_COMMAND 128
#define MAX_GARDENERS 2
#define MAX_CONNECTIONS 128

bool parse_integer(const char *text, long min, long max, long *value);
bool parse_real(const char *text, double *value);
int udp_bind(const char *ip, const char *port);
int udp_connect(const char *ip, const char *port);
int64_t monotonic_ms(void);

#endif
