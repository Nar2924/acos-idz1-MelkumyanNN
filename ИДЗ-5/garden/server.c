#include "server.h"
#include "../common/net.h"
#include <unistd.h>

#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

enum { OUTPUT_LIMIT = 512 * 1024, SHUTDOWN_MS = 1500, MAX_DRAIN_MS = 10000 };
typedef enum { UNREGISTERED, GARDENER, MONITOR } Role;

// Один сокет у сервера. Для каждого адреса храним сеанс и последний ответ.
typedef struct {
    struct sockaddr_in address;
    unsigned long long session, sequence;
    int64_t last_seen;
    char reply[PACKET];
    size_t reply_size;
    Role role;
    char command[MAX_COMMAND];
    // Очередь строк, ещё не включённых в ответ.
    char *output;
    size_t sent;
    size_t used;
    size_t capacity;
    bool closing;
    bool broken;
    int gardener_id;
    double speed;
    int flower_id;
    bool ready;
} Connection;

// Запоздалая копия регистрации не должна оживить ушедшего клиента.
typedef struct {
    struct sockaddr_in address;
    unsigned long long session;
    int64_t until;
} ClosedSession;

typedef struct {
    Garden *garden;
    ClosedSession closed[MAX_CONNECTIONS];
    unsigned next_closed;
    int64_t drain_until;
    Connection clients[MAX_CONNECTIONS];
    FILE *log;
    bool running;
    bool local_output;
    int64_t started_at;
    int gardener_count;
} Server;

static void queue_bytes(Connection *client, const char *data, size_t length) {
    if (client->broken) {
        return;
    }
    size_t pending = client->used - client->sent;
    if (pending + length > OUTPUT_LIMIT) {
        client->broken = true;
        return;
    }
    if (client->used + length > client->capacity && client->sent) {
        memmove(client->output, client->output + client->sent, pending);
        client->sent = 0;
        client->used = pending;
    }
    if (client->used + length > client->capacity) {
        size_t capacity = client->capacity ? client->capacity : 1024;
        while (capacity < client->used + length) {
            capacity *= 2;
        }
        char *output = realloc(client->output, capacity);
        if (!output) {
            client->broken = true;
            return;
        }
        client->output = output;
        client->capacity = capacity;
    }
    memcpy(client->output + client->used, data, length);
    client->used += length;
}

static void queue_line(Connection *client, const char *format, ...) {
    char line[256];
    va_list arguments;
    va_start(arguments, format);
    int length = vsnprintf(line, sizeof(line) - 1, format, arguments);
    va_end(arguments);
    if (length < 0 || (size_t)length >= sizeof(line) - 1) {
        client->broken = true;
        return;
    }
    line[length++] = '\n';
    queue_bytes(client, line, (size_t)length);
}

static void log_line(Server *server, const char *line) {
    fputs(line, stdout);
    if (server->log) {
        fputs(line, server->log);
    }
}

static void event(Server *server, const char *format, ...) {
    char detail[256];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(detail, sizeof(detail), format, arguments);
    va_end(arguments);

    char line[320];
    int length =
        snprintf(line, sizeof(line), "EVENT [t=%.3f] %s\n", server->garden->current_time, detail);
    // В базовом режиме клумба показывает только свои переходы и входящие запросы.
    // Подписчики независимо от режима получают полную последовательность.
    if (!server->local_output || !strncmp(detail, "STATE ", 6) ||
        !strncmp(detail, "WATER_SELECT ", 13) || !strncmp(detail, "START ", 6))
        log_line(server, line);
    for (int i = 0; i < MAX_CONNECTIONS; ++i) {
        Connection *client = &server->clients[i];
        if (client->role == MONITOR && !client->closing) {
            queue_bytes(client, line, (size_t)length);
        }
    }
}

static Connection *find_gardener(Server *server, int id) {
    for (int i = 0; i < MAX_CONNECTIONS; ++i) {
        Connection *client = &server->clients[i];
        if (client->role == GARDENER && client->gardener_id == id) {
            return client;
        }
    }
    return NULL;
}

static void discard_client(Connection *client) {
    free(client->output);
    *client = (Connection){.flower_id = -1};
}

static void monitor_event(Server *server, Connection *client, const char *action) {
    char ip[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &client->address.sin_addr, ip, sizeof(ip));
    event(server, "MONITOR_%s ip=%s port=%u", action, ip,
          (unsigned)ntohs(client->address.sin_port));
}

static void cancel_work(Server *server, Connection *client) {
    int flower_id = client->flower_id;
    if (flower_id < 0)
        return;
    Flower *flower = &server->garden->flowers[flower_id];
    garden_cancel_watering(server->garden, flower);
    client->flower_id = -1;
    event(server, "WATER_CANCEL gardener=%d flower=%d moisture=%.3f", client->gardener_id,
          flower_id, flower->moisture);
}

static void disconnect_client(Server *server, Connection *client) {
    if (client->role != UNREGISTERED) {
        server->closed[server->next_closed++ % MAX_CONNECTIONS] =
            (ClosedSession){client->address, client->session, monotonic_ms() + SESSION_MS};
    }
    if (client->role == GARDENER) {
        int id = client->gardener_id;
        --server->gardener_count;
        cancel_work(server, client);
        event(server, "GARDENER_LEFT id=%d", id);
    }
    if (client->role == MONITOR)
        monitor_event(server, client, "LEFT");
    discard_client(client);
}

static void snapshot(const Server *server, Connection *client) {
    const Garden *garden = server->garden;
    queue_line(client, "SNAPSHOT phase=%s time=%.3f flowers=%d alive=%d gardeners=%d",
               server->running ? "running" : "waiting", garden->current_time,
               garden->config.flower_count, garden->alive_count, server->gardener_count);
    const Config *cfg = &garden->config;
    queue_line(client, "CONFIG wilt=%g dry=%g volume=%g protection=%g duration=%g step_ms=%d",
               cfg->wilt_threshold, cfg->dry_threshold, cfg->water_volume, cfg->protection_interval,
               cfg->duration, cfg->time_step_ms);
    for (int i = 0; i < garden->config.flower_count; ++i) {
        const Flower *flower = &garden->flowers[i];
        queue_line(client,
                   "FLOWER id=%d state=%s moisture=%.3f gardener=%d remaining=%.3f "
                   "protected_until=%.3f watered=%d dry_rate=%.6g",
                   i, flower_state_name(flower->state), flower->moisture, flower->watering_by,
                   flower->remaining_water, flower->protected_until, flower->water_count,
                   flower->dry_rate);
    }
    for (int i = 0; i < MAX_CONNECTIONS; ++i) {
        const Connection *gardener = &server->clients[i];
        if (gardener->role == GARDENER && !gardener->closing) {
            queue_line(client, "GARDENER id=%d speed=%.3g flower=%d", gardener->gardener_id,
                       gardener->speed, gardener->flower_id);
        }
    }
    queue_line(client, "SNAPSHOT_END");
}

static void reject(Connection *client, const char *reason) {
    queue_line(client, "ERROR %s", reason);
    client->closing = true;
}

static void register_client(Server *server, Connection *client) {
    if (strcmp(client->command, "MONITOR") == 0) {
        client->role = MONITOR;
        snapshot(server, client);
        monitor_event(server, client, "JOIN");
        return;
    }

    char role[16], id_text[32], speed_text[64], extra;
    long id;
    double speed;
    if (sscanf(client->command, "%15s %31s %63s %c", role, id_text, speed_text, &extra) != 3 ||
        strcmp(role, "GARDENER") != 0 || !parse_integer(id_text, 0, INT_MAX, &id) ||
        !parse_real(speed_text, &speed) || speed <= 0.0) {
        reject(client, "expected MONITOR or GARDENER <id> <speed>");
        return;
    }

    if (server->gardener_count == MAX_GARDENERS) {
        reject(client, "gardener limit reached");
        return;
    }
    if (id == 0) {
        id = 1;
        while (find_gardener(server, (int)id)) {
            ++id;
        }
    } else if (find_gardener(server, (int)id)) {
        reject(client, "gardener id already in use");
        return;
    }
    client->role = GARDENER;
    client->gardener_id = (int)id;
    client->speed = speed;
    ++server->gardener_count;
    client->ready = true;
    queue_line(client, "CONNECTED gardener=%d speed=%.3g", client->gardener_id, speed);
    if (server->running) {
        queue_line(client, "START time=%.3f", server->garden->current_time);
    } else {
        queue_line(client, "WAIT for simulation start");
    }
    event(server, "GARDENER_JOIN id=%d speed=%.3g", client->gardener_id, speed);
}

static void select_flower(Server *server, Connection *client) {
    char id_text[32], cycles_text[32], extra;
    long id, cycles;
    Garden *garden = server->garden;
    if (sscanf(client->command, "SELECT %31s %31s %c", id_text, cycles_text, &extra) != 2 ||
        !parse_integer(id_text, 0, garden->config.flower_count - 1, &id) ||
        !parse_integer(cycles_text, 0, INT_MAX, &cycles)) {
        reject(client, "expected SELECT <flower> <cycles>");
        return;
    }

    Flower *flower = &garden->flowers[id];
    FlowerState previous = flower->state;
    client->ready = false;
    event(server, "WATER_SELECT gardener=%d flower=%ld", client->gardener_id, id);
    WateringResult result =
        garden_try_watering(garden, (int)id, (int)cycles, client->gardener_id, client->speed);
    if (result == WATER_STARTED) {
        client->flower_id = (int)id;
        queue_line(client, "WATERING flower=%ld volume=%.3f", id, garden->config.water_volume);
        event(server, "WATER_START gardener=%d flower=%ld moisture=%.3f speed=%.3g",
              client->gardener_id, id, flower->moisture, client->speed);
    } else if (result == WATER_OVERFLOW) {
        client->ready = true;
        queue_line(client, "OVERWATER flower=%ld", id);
        event(server, "OVERWATER gardener=%d flower=%ld protected_until=%.3f", client->gardener_id,
              id, flower->protected_until);
        event(server, "STATE flower=%ld %s -> %s moisture=%.3f", id, flower_state_name(previous),
              flower_state_name(flower->state), flower->moisture);
    } else {
        event(server, "WATER_RETRY gardener=%d flower=%ld", client->gardener_id, id);
        queue_line(client, "RETRY flower=%ld", id);
        client->ready = true;
    }
}

// В длинные промежутки без переходов состояний наблюдатель видит ход модели.
static void report_status(Server *server) {
    const Garden *g = server->garden;
    int busy = 0, wilting = 0, driest = -1;
    for (int i = 0; i < g->config.flower_count; ++i) {
        const Flower *f = &g->flowers[i];
        if (f->dead)
            continue;
        busy += f->watering_by != -1;
        wilting += f->state == FLOWER_WILTING;
        if (driest == -1 || f->moisture < g->flowers[driest].moisture)
            driest = i;
    }
    if (driest >= 0)
        event(server, "STATUS alive=%d wilting=%d busy=%d gardeners=%d driest=%d moisture=%.3f",
              g->alive_count, wilting, busy, server->gardener_count, driest,
              g->flowers[driest].moisture);
}

static void start_simulation(Server *server, int64_t now) {
    server->running = true;
    server->started_at = now;
    event(server, "START gardeners=%d", server->gardener_count);
    for (int i = 0; i < MAX_CONNECTIONS; ++i) {
        Connection *client = &server->clients[i];
        if (client->role == GARDENER && !client->closing) {
            queue_line(client, "START time=0.000");
        }
    }
}

static void notify_change(void *context, GardenEvent kind, int flower_id, int previous) {
    Server *server = context;
    const Flower *flower = &server->garden->flowers[flower_id];
    if (kind == WATERING_FINISHED) {
        int gardener_id = previous;
        Connection *client = find_gardener(server, gardener_id);
        if (client) {
            client->flower_id = -1;
            client->ready = true;
            queue_line(client, "DONE flower=%d moisture=%.3f protected_until=%.3f", flower_id,
                       flower->moisture, flower->protected_until);
        }
        event(server, "WATER_DONE gardener=%d flower=%d moisture=%.3f protected_until=%.3f",
              gardener_id, flower_id, flower->moisture, flower->protected_until);
    } else {
        event(server, "STATE flower=%d %s -> %s moisture=%.3f", flower_id,
              flower_state_name((FlowerState)previous), flower_state_name(flower->state),
              flower->moisture);
    }
}

static void offer_work(Server *server) {
    const Garden *garden = server->garden;
    for (int i = 0; i < MAX_CONNECTIONS; ++i) {
        Connection *client = &server->clients[i];
        if (!client->ready || client->closing || client->broken) {
            continue;
        }
        bool offered = false;
        for (int flower_id = 0; flower_id < garden->config.flower_count; ++flower_id) {
            const Flower *flower = &garden->flowers[flower_id];
            if (garden_is_available(garden, flower)) {
                queue_line(client, "OPTION flower=%d moisture=%.17g cycles=%d", flower_id,
                           flower->moisture, flower->water_count);
                offered = true;
            }
        }
        if (offered) {
            queue_line(client, "OPTIONS_END");
            client->ready = false;
        }
    }
}

static void finish_simulation(Server *server, const char *reason) {
    const Garden *garden = server->garden;
    for (int i = 0; i < MAX_CONNECTIONS; ++i) {
        Connection *client = &server->clients[i];
        if (client->role == GARDENER && client->flower_id >= 0) {
            queue_line(client, "CANCEL flower=%d reason=%s", client->flower_id, reason);
            cancel_work(server, client);
        }
    }
    int counts[FLOWER_DEAD_OVERWATER + 1] = {0};
    long long cycles = 0;
    for (int i = 0; i < garden->config.flower_count; ++i) {
        ++counts[garden->flowers[i].state];
        cycles += garden->flowers[i].water_count;
    }
    if (strcmp(reason, "all_dead") == 0 && counts[FLOWER_DEAD_OVERWATER] == 0) {
        reason = "all_dried";
    }

    char end[256];
    int length =
        snprintf(end, sizeof(end),
                 "END reason=%s time=%.3f alive=%d total=%d normal=%d watered=%d wilting=%d "
                 "dried=%d overwater=%d cycles=%lld\n",
                 reason, garden->current_time, garden->alive_count, garden->config.flower_count,
                 counts[FLOWER_NORMAL], counts[FLOWER_WATERED], counts[FLOWER_WILTING],
                 counts[FLOWER_DRIED], counts[FLOWER_DEAD_OVERWATER], cycles);
    log_line(server, end);
    for (int i = 0; i < MAX_CONNECTIONS; i++) {
        Connection *c = &server->clients[i];
        if (c->role != UNREGISTERED)
            queue_bytes(c, end, (size_t)length);
    }
}

// В датаграмму входят только целые строки. Повтор запроса вернёт ту же копию.
static void build_reply(Connection *c) {
    int prefix = snprintf(c->reply, PACKET, "%llu %llu\n", c->session, c->sequence);
    if (prefix < 0 || prefix >= PACKET) {
        c->broken = true;
        return;
    }
    size_t n = (size_t)prefix;
    size_t length = c->used - c->sent;
    if (length > PACKET - n)
        length = PACKET - n;
    while (length && c->output[c->sent + length - 1] != '\n')
        --length;
    if (length)
        memcpy(c->reply + n, c->output + c->sent, length);
    c->sent += length;
    c->reply_size = n + length;
}

static bool same_address(struct sockaddr_in a, struct sockaddr_in b) {
    return a.sin_port == b.sin_port && a.sin_addr.s_addr == b.sin_addr.s_addr;
}

// Не используем числовые поля scanf для непроверенных больших чисел.
static bool read_number(char **cursor, unsigned long long *out) {
    char *start = *cursor;
    if (*start < '0' || *start > '9')
        return false;
    errno = 0;
    *out = strtoull(start, cursor, 10);
    if (errno || !*out || **cursor != ' ')
        return false;
    ++*cursor;
    return true;
}

static void receive_request(Server *s, int fd, bool finishing) {
    struct sockaddr_in addr;
    socklen_t size = sizeof(addr);
    char packet[256];
    ssize_t n = recvfrom(fd, packet, sizeof(packet), 0, (struct sockaddr *)&addr, &size);
    if (n <= 0 || n >= (ssize_t)sizeof(packet) || memchr(packet, 0, (size_t)n))
        return;
    packet[n] = 0;
    unsigned long long session, seq;
    char *command = packet;
    if (!read_number(&command, &session) || !read_number(&command, &seq) || !*command ||
        strlen(command) >= MAX_COMMAND || strpbrk(command, "\r\n"))
        return;
    int available = 0;
    Connection *c = NULL, *slot = NULL;
    for (int i = 0; i < MAX_CONNECTIONS; i++) {
        Connection *p = &s->clients[i];
        if (!p->session) {
            slot = p;
            ++available;
        } else if (p->session == session && same_address(addr, p->address)) {
            c = p;
        }
    }
    if (!strcmp(command, "BYE")) {
        if (c && seq > c->sequence) {
            if (finishing)
                discard_client(c);
            else
                disconnect_client(s, c);
        }
        return;
    }
    if (!c) {
        if (seq == 1) {
            for (int i = 0; i < MAX_CONNECTIONS; ++i) {
                ClosedSession *old = &s->closed[i];
                if (old->session == session && same_address(old->address, addr) &&
                    old->until > monotonic_ms())
                    return;
            }
        }
        // Наблюдатели не могут занять места, необходимые двум садовникам.
        bool reserved =
            !strcmp(command, "MONITOR") && available <= MAX_GARDENERS - s->gardener_count;
        if (finishing || seq != 1 || !slot || reserved) {
            char error[128];
            int len = snprintf(error, sizeof(error), "%llu %llu\nERROR unavailable session\n",
                               session, seq);
            if (len > 0 && (size_t)len < sizeof(error))
                sendto(fd, error, (size_t)len, 0, (struct sockaddr *)&addr, size);
            return;
        }
        c = slot;
        *c = (Connection){.session = session, .address = addr, .flower_id = -1};
    }
    // Только следующий номер выполняет команду. Дубликат получит сохранённый ответ.
    if (seq == c->sequence + 1) {
        c->sequence = seq;
        strcpy(c->command, command);
        if (seq == 1)
            register_client(s, c);
        else if (!finishing && strcmp(command, "POLL")) {
            if (s->running && c->role == GARDENER && c->flower_id == -1 &&
                !strncmp(command, "SELECT ", 7))
                select_flower(s, c);
            else
                reject(c, "unexpected command");
        }
        build_reply(c);
        if (finishing && c->sent < c->used)
            s->drain_until = monotonic_ms() + SHUTDOWN_MS;
    }
    if (seq != c->sequence)
        return;
    c->last_seen = monotonic_ms();
    sendto(fd, c->reply, c->reply_size, 0, (struct sockaddr *)&addr, size);
    if (c->closing || c->broken)
        disconnect_client(s, c);
}

int run_server(int fd, Garden *garden, int start_count, bool local_output,
               const volatile sig_atomic_t *stop) {
    Server s = {
        .garden = garden, .local_output = local_output, .log = fopen("simulation.log", "w")};
    if (s.log)
        setvbuf(s.log, NULL, _IOLBF, 0);
    else
        perror("simulation.log");
    if (!garden->alive_count)
        puts("Живых цветов нет.");
    else if (start_count < 0)
        puts("Нажмите Enter для старта.");
    else
        printf("Автостарт после подключения садовников: %d\n", start_count);
    const char *reason = "signal";
    int result = 0;
    int64_t elapsed = 0, next_status = 1000;
    double duration = garden->config.duration;
    while (!*stop) {
        int64_t now = monotonic_ms();
        for (int i = 0; i < MAX_CONNECTIONS; i++) {
            Connection *c = &s.clients[i];
            if (c->session && (now - c->last_seen >= SESSION_MS || c->broken))
                disconnect_client(&s, c);
        }
        // Даже при ручном запуске погибшая изначально клумба не ждёт клиентов.
        if (!garden->alive_count) {
            reason = "all_dead";
            break;
        }
        if (!s.running && start_count >= 0 && s.gardener_count >= start_count)
            start_simulation(&s, now);
        int timeout = 100;
        if (s.running) {
            if (duration > 0 && garden->current_time >= duration) {
                reason = "duration";
                break;
            }
            int64_t next = elapsed + garden->config.time_step_ms;
            double target = (double)next / 1000.0;
            if (duration > 0 && target > duration) {
                target = duration;
                next = (int64_t)(duration * 1000);
            }
            int64_t wait = s.started_at + next - now;
            if (wait <= 0) {
                garden_tick(garden, target, notify_change, &s);
                elapsed = next;
                if (elapsed >= next_status) {
                    report_status(&s);
                    next_status = (elapsed / 1000 + 1) * 1000;
                }
                continue;
            }
            if (wait < timeout)
                timeout = (int)wait;
            offer_work(&s);
        }
        struct pollfd fds[] = {{fd, POLLIN, 0},
                               {!s.running && start_count < 0 ? STDIN_FILENO : -1, POLLIN, 0}};
        if (poll(fds, 2, timeout) < 0) {
            if (errno == EINTR)
                continue;
            perror("poll");
            reason = "server_error";
            result = -1;
            break;
        }
        // Ошибка доставки одной датаграммы не должна останавливать других клиентов.
        if (fds[0].revents & POLLERR) {
            int error = 0;
            socklen_t size = sizeof(error);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) < 0) {
                perror("SO_ERROR");
                reason = "server_error";
                result = -1;
                break;
            }
            if (error)
                fprintf(stderr, "UDP: %s\n", strerror(error));
        }
        if (fds[0].revents & (POLLHUP | POLLNVAL)) {
            reason = "server_error";
            result = -1;
            break;
        }
        if (fds[0].revents & POLLIN)
            receive_request(&s, fd, false);
        if (fds[1].revents & (POLLIN | POLLHUP)) {
            char ch;
            if (read(STDIN_FILENO, &ch, 1) <= 0 || ch == '\n')
                start_simulation(&s, monotonic_ms());
        }
    }
    finish_simulation(&s, reason);
    // Оставляем время на получение END, включая повторные запросы.
    int64_t deadline = monotonic_ms() + MAX_DRAIN_MS;
    s.drain_until = monotonic_ms() + SHUTDOWN_MS;
    while (monotonic_ms() < s.drain_until && monotonic_ms() < deadline) {
        int i = 0;
        while (i < MAX_CONNECTIONS && !s.clients[i].session)
            ++i;
        if (i == MAX_CONNECTIONS)
            break;
        struct pollfd p = {fd, POLLIN, 0};
        if (poll(&p, 1, 50) > 0 && (p.revents & POLLIN))
            receive_request(&s, fd, true);
    }
    for (int i = 0; i < MAX_CONNECTIONS; i++)
        discard_client(&s.clients[i]);
    if (s.log)
        fclose(s.log);
    close(fd);
    return result;
}
