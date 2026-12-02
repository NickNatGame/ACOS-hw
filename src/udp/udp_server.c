#include "udp_philosophers.h"
#include "console.h"

#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    UdpPeer peer;
    int state, completed;
    long long deadline, hungry_since;
} Philosopher;

typedef struct {
    Parameters p;
    int fd, started, finished, dirty, io_failed;
    Philosopher clients[MAX_PHILOSOPHERS];
    UdpPeer observers[UDP_MAX_OBSERVERS];
    int forks[MAX_PHILOSOPHERS], queue[MAX_PHILOSOPHERS], size;
    uint32_t revision;
    long long start, last_snapshot, total_wait, longest_wait, meals;
} Server;

static void changed(Server *s) { s->dirty = 1; s->revision++; }

static UdpMessage snapshot(const Server *s)
{
    UdpMessage m = {.type = U_SNAPSHOT, .count = (uint32_t)s->p.count,
        .cycles = (uint32_t)s->p.cycles, .revision = s->revision,
        .length = (uint32_t)(3 * s->p.count)};
    for (int i = 0; i < s->p.count; i++) {
        m.payload[3*i] = (uint32_t)s->clients[i].state;
        m.payload[3*i+1] = (uint32_t)s->clients[i].completed;
        m.payload[3*i+2] = (uint32_t)s->forks[i];
    }
    return m;
}

static void broadcast(Server *s, long long now, int force)
{
    if (!force && (!s->dirty || now - s->last_snapshot < s->p.display_delay)) return;
    UdpMessage m = snapshot(s);
    for (int i = 0; i < UDP_MAX_OBSERVERS; i++)
        if (s->observers[i].active) udp_enqueue(&s->observers[i], m);
    s->last_snapshot = now; s->dirty = 0;
}

static void disconnect_philosopher(Server *s, int slot, const char *reason)
{
    Philosopher *c = &s->clients[slot];
    c->peer.active = 0;
    for (int i = 0; i < s->p.count; i++) if (s->forks[i] == slot + 1) s->forks[i] = 0;
    int size = 0;
    for (int i = 0; i < s->size; i++)
        if (s->queue[i] != slot) s->queue[size++] = s->queue[i];
    s->size = size;
    if (c->state != DONE) c->state = UNJOINED;
    print_log("Сервер: философ %d отключён (%s); завершено циклов %d, обе вилки освобождены.\n",
              slot + 1, reason, c->completed);
    changed(s);
}

static int duration(int minimum, int maximum)
{
    return minimum + (int)(rand() % ((long long)maximum - minimum + 1));
}

static void think(Server *s, int slot, int type, long long now)
{
    Philosopher *c = &s->clients[slot];
    int delay = duration(s->p.think_min, s->p.think_max);
    c->state = THINKING; c->deadline = now + delay;
    udp_enqueue(&c->peer, (UdpMessage){.type = (uint32_t)type, .value = (uint32_t)delay});
    print_log("Сервер: философ %d начал размышление на %d ms.\n", slot + 1, delay);
    changed(s);
}

static void give_forks(Server *s, long long now)
{
    /* Строгий FIFO: никто не обходит ожидающего во главе очереди. */
    while (s->size) {
        int slot = s->queue[0], right = (slot + 1) % s->p.count;
        if (s->forks[slot] || s->forks[right]) break;
        memmove(s->queue, s->queue + 1, (size_t)(--s->size) * sizeof(s->queue[0]));
        Philosopher *c = &s->clients[slot];
        s->forks[slot] = s->forks[right] = slot + 1;
        c->state = EATING;
        int delay = duration(s->p.eat_min, s->p.eat_max);
        c->deadline = now + delay;
        long long wait = now - c->hungry_since;
        s->total_wait += wait;
        if (wait > s->longest_wait) s->longest_wait = wait;
        udp_enqueue(&c->peer, (UdpMessage){.type = U_EAT, .value = (uint32_t)delay});
        print_log("Сервер: выдал философу %d вилки %d и %d, ожидание %lld ms, еда %d ms.\n",
                  slot + 1, slot + 1, right + 1, wait, delay);
        changed(s);
    }
}

static int limit_reached(const Server *s, long long now)
{
    if (!s->started) return 0;
    if (s->p.time_limit && now - s->start >= s->p.time_limit) return 1;
    for (int i = 0; i < s->p.count; i++)
        if (s->clients[i].state == HUNGRY && now - s->clients[i].hungry_since >= s->p.max_wait)
            return 1;
    return 0;
}

static void reject(Server *s, const struct sockaddr_in *address, const UdpMessage *join)
{
    UdpMessage m = {.type = U_STOP, .id = join->id, .session_hi = join->session_hi,
                    .session_lo = join->session_lo, .seq = 1, .value = 1};
    udp_send(s->fd, address, &m);
    print_log("Сервер: отклонена регистрация ID=%u (занятое место, старая сессия или лимит наблюдателей).\n", join->id);
}

static int session_matches(const UdpPeer *p, const UdpMessage *m)
{
    return p->session_hi == m->session_hi && p->session_lo == m->session_lo;
}

static void join_peer(Server *s, const struct sockaddr_in *address,
                      const UdpMessage *m, long long now)
{
    if (m->seq || m->value || m->count || m->cycles || m->revision || m->length ||
        (m->type == U_JOIN && (!m->id || m->id > (unsigned)s->p.count)) ||
        (m->type == U_OBSERVER_JOIN && m->id)) return;
    UdpPeer *p = NULL;
    if (m->type == U_JOIN) {
        p = &s->clients[m->id - 1].peer;
        if (session_matches(p, m)) {
            if (p->active && udp_same_address(&p->address, address)) p->last_seen = now;
            else reject(s, address, m);
            return;
        }
        if (p->active) { reject(s, address, m); return; }
    } else {
        for (int i = 0; i < UDP_MAX_OBSERVERS; i++) {
            UdpPeer *o = &s->observers[i];
            if (o->active && session_matches(o, m) && udp_same_address(&o->address, address)) {
                o->last_seen = now;
                return;
            }
            if (!o->active && !p) p = o;
        }
        if (!p) { reject(s, address, m); return; }
    }
    udp_peer_init(p, address, m, now);
    int completed = m->id ? s->clients[m->id - 1].completed : 0;
    udp_enqueue(p, (UdpMessage){.type = U_CONFIG, .value = (uint32_t)completed,
        .count = (uint32_t)s->p.count, .cycles = (uint32_t)s->p.cycles});
    if (!m->id) {
        print_log("Сервер: подключён наблюдатель.\n");
        udp_enqueue(p, snapshot(s));
        return;
    }
    print_log("Сервер: подключён философ %u, сохранено циклов %d.\n", m->id, completed);
    s->clients[m->id - 1].state = completed == s->p.cycles ? DONE : READY;
    changed(s);
    if (s->started) {
        if (completed < s->p.cycles) think(s, (int)m->id - 1, U_START, now);
    } else {
        int active = 0;
        for (int i = 0; i < s->p.count; i++) active += s->clients[i].peer.active;
        if (active == s->p.count) {
            s->started = 1; s->start = now;
            for (int i = 0; i < s->p.count; i++) think(s, i, U_START, now);
        }
    }
}

static void handle(Server *s, int slot, const UdpMessage *m, long long now)
{
    Philosopher *c = &s->clients[slot];
    if (m->value || m->count || m->cycles || m->revision || m->length) goto invalid;
    if (m->type == U_LEAVE) { disconnect_philosopher(s, slot, "LEAVE"); return; }
    if (!s->started) goto invalid;
    if (m->type == U_HUNGRY && c->state == THINKING && now >= c->deadline) {
        c->state = HUNGRY; c->hungry_since = now;
        s->queue[s->size++] = slot;
        print_log("Сервер: философ %d закончил размышление, проголодался, запросил вилки %d и %d.\n",
                  slot + 1, slot + 1, (slot + 1) % s->p.count + 1);
        changed(s);
        return;
    }
    if (m->type == U_FINISH && c->state == EATING && now >= c->deadline) {
        s->forks[slot] = s->forks[(slot + 1) % s->p.count] = 0;
        c->completed++; s->meals++;
        print_log("Сервер: философ %d закончил есть, освободил вилки %d и %d; цикл %d/%d.\n",
                  slot + 1, slot + 1, (slot + 1) % s->p.count + 1, c->completed, s->p.cycles);
        if (c->completed == s->p.cycles) { c->state = DONE; s->finished++; }
        else think(s, slot, U_CONTINUE, now);
        changed(s);
        return;
    }
invalid:
    disconnect_philosopher(s, slot, "недопустимый переход протокола");
}

static void receive_packets(Server *s, long long now, int closing)
{
    /* Ограниченная пачка не даёт потоку дейтаграмм вытеснить таймеры. */
    for (int batch = 0; batch < 128; batch++) {
        struct sockaddr_in address;
        UdpMessage m;
        int got = udp_receive(s->fd, &address, &m);
        if (got == 0) break;
        if (got == -1) { s->io_failed = 1; break; }
        if (got == -2) continue;
        if (m.type == U_JOIN || m.type == U_OBSERVER_JOIN) {
            if (!closing) join_peer(s, &address, &m, now);
            continue;
        }
        UdpPeer *p = NULL;
        if (m.id && m.id <= (unsigned)s->p.count) p = &s->clients[m.id - 1].peer;
        if (!m.id) for (int i = 0; i < UDP_MAX_OBSERVERS; i++) {
            UdpPeer *o = &s->observers[i];
            if (o->active && session_matches(o, &m) && udp_same_address(&o->address, &address)) { p = o; break; }
        }
        if (!p || !p->active || !session_matches(p, &m) || !udp_same_address(&p->address, &address)) continue;
        if (!udp_accept(s->fd, p, &m, now) || closing) continue;
        if (m.id) handle(s, (int)m.id - 1, &m, now);
        else if (m.type == U_LEAVE && !m.value && !m.count && !m.cycles && !m.revision && !m.length) {
            p->active = 0; print_log("Сервер: наблюдатель отключён (LEAVE).\n");
        } else p->active = 0;
    }
}

static void maintain(Server *s, long long now, int closing)
{
    for (int i = 0; i < s->p.count; i++) {
        UdpPeer *p = &s->clients[i].peer;
        if (!p->active) continue;
        if (!closing && (p->failed || now - p->last_seen >= UDP_LEASE_MS))
            disconnect_philosopher(s, i, "истёк heartbeat/ошибка отправки");
        else udp_tick(s->fd, p, now);
    }
    for (int i = 0; i < UDP_MAX_OBSERVERS; i++) {
        UdpPeer *p = &s->observers[i];
        if (!p->active) continue;
        if (p->failed || (!closing && now - p->last_seen >= UDP_LEASE_MS)) {
            p->active = 0; print_log("Сервер: наблюдатель отключён (таймаут).\n");
        } else udp_tick(s->fd, p, now);
    }
}

static void shutdown_server(Server *s, int result)
{
    for (int i = 0; i < s->p.count; i++) {
        if (s->clients[i].state == EATING)
            print_log("Сервер: еда философа %d прервана, цикл не засчитан, обе вилки освобождены.\n", i + 1);
        s->forks[i] = 0;
        if (s->clients[i].state != DONE) s->clients[i].state = STOPPED;
        print_log("Итог: философ %d, завершено %d/%d циклов.\n", i + 1,
                  s->clients[i].completed, s->p.cycles);
    }
    changed(s);
    long long start = udp_now();
    if (start < 0) return;
    broadcast(s, start, 1);
    UdpMessage stop = {.type = U_STOP, .value = (uint32_t)result};
    for (int i = 0; i < s->p.count; i++)
        if (s->clients[i].peer.active) udp_enqueue(&s->clients[i].peer, stop);
    for (int i = 0; i < UDP_MAX_OBSERVERS; i++)
        if (s->observers[i].active) udp_enqueue(&s->observers[i], stop);
    /* STOP повторяется до ACK; недоступный узел не удерживает сервер навсегда. */
    while (1) {
        long long now = udp_now();
        if (now < 0 || now - start >= UDP_LEASE_MS) break;
        maintain(s, now, 1);
        int pending = 0;
        for (int i = 0; i < s->p.count; i++) pending |= s->clients[i].peer.active && s->clients[i].peer.size;
        for (int i = 0; i < UDP_MAX_OBSERVERS; i++) pending |= s->observers[i].active && s->observers[i].size;
        if (!pending) break;
        struct pollfd item = {.fd = s->fd, .events = POLLIN};
        if (poll(&item, 1, 10) < 0 && errno != EINTR) break;
        receive_packets(s, now, 1);
        if (s->io_failed) break;
    }
}

int run_udp_server(const struct sockaddr_in *address, const Parameters *parameters)
{
    Server *s = calloc(1, sizeof(*s));
    if (!s) { perror("calloc"); return 1; }
    s->p = *parameters; s->fd = udp_socket();
    if (s->fd < 0 || bind(s->fd, (const struct sockaddr *)address, sizeof(*address)) < 0) {
        perror("UDP-сервер"); if (s->fd >= 0) close(s->fd); free(s); return 1;
    }
    srand((unsigned)parameters->seed);
    print_log("ГОТОВО: UDP %s:%u, ожидаем %d философов, FIFO.\n",
              inet_ntoa(address->sin_addr), ntohs(address->sin_port), parameters->count);
    long long waiting = udp_now();
    int result = 0;
    const char *reason = "все философы выполнили заданные циклы";
    while (s->finished < s->p.count) {
        long long now = udp_now();
        if (now < 0 || waiting < 0) { result = 1; reason = "ошибка часов"; break; }
        if (received_signal() || output_failed()) {
            result = received_signal() ? 128 + received_signal() : 1;
            reason = "сигнал или ошибка вывода сервера"; break;
        }
        if (!s->started && now - waiting >= UDP_JOIN_TIMEOUT_MS) {
            result = 1; reason = "не все философы подключились за 60 секунд"; break;
        }
        if (limit_reached(s, now)) { result = 2; reason = "лимит времени или ожидания вилок"; break; }
        maintain(s, now, 0);
        give_forks(s, now);
        broadcast(s, now, 0);
        struct pollfd item = {.fd = s->fd, .events = POLLIN};
        if (poll(&item, 1, 10) < 0 && errno != EINTR) { result = 1; reason = "ошибка poll"; break; }
        receive_packets(s, udp_now(), 0);
        if (s->io_failed) { result = 1; reason = "ошибка recvfrom"; break; }
    }
    print_log("Сервер: завершение — %s (код %d).\n", reason, result);
    print_log("Статистика: завершено приёмов пищи %lld, сумма ожиданий %lld ms, максимум ожидания %lld ms.\n",
              s->meals, s->total_wait, s->longest_wait);
    shutdown_server(s, result);
    close(s->fd); free(s);
    return output_failed() ? 1 : result;
}
