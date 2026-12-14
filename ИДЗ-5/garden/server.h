#ifndef SERVER_H
#define SERVER_H

#include "garden_logic.h"
#include <signal.h>

int run_server(int fd, Garden *garden, int start_count, bool local_output,
               const volatile sig_atomic_t *stop);

#endif
