#include "udp_philosophers.h"
#include "console.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <unistd.h>

static int valid_stop(const UdpMessage *m)
{
    return !m->count && !m->cycles && !m->revision && !m->length &&
        (m->value == 0 || m->value == 1 || m->value == 2 || m->value == 130 || m->value == 143);
}

static int print_snapshot(const UdpMessage *m, int count, int cycles)
{
    const char *names[] = {"отключён/ожидает", "готов", "думает", "голоден", "ест", "завершил", "остановлен"};
    if (m->value || m->count != (unsigned)count || m->cycles != (unsigned)cycles ||
        m->length != (unsigned)(3 * count)) return -1;
    for (int i = 0; i < count; i++) {
        if (m->payload[3*i] > STOPPED || m->payload[3*i+1] > (unsigned)cycles ||
            m->payload[3*i+2] > (unsigned)count) return -1;
    }
    print_log("Наблюдатель: снимок %u | ", m->revision);
    for (int i = 0; i < count; i++)
        print_log("P%d=%s(%u/%d) ", i + 1, names[m->payload[3*i]], m->payload[3*i+1], cycles);
    print_log("| вилки: ");
    for (int i = 0; i < count; i++) {
        if (m->payload[3*i+2]) print_log("F%d=P%u ", i + 1, m->payload[3*i+2]);
        else print_log("F%d=свободна ", i + 1);
    }
    print_log("\n");
    return 0;
}

static void leave_server(int fd, UdpPeer *p)
{
    udp_enqueue(p, (UdpMessage){.type = U_LEAVE});
    long long start = udp_now();
    /* Завершаем очередь до LEAVE, ожидание подтверждения ограничено. */
    while (start >= 0 && p->size) {
        long long now = udp_now();
        if (now < 0 || now - start >= 500) break;
        udp_tick(fd, p, now);
        struct pollfd item = {.fd = fd, .events = POLLIN};
        if (poll(&item, 1, 10) < 0 && errno != EINTR) break;
        struct sockaddr_in source;
        UdpMessage m;
        int got = udp_receive(fd, &source, &m);
        if (got == 1 && udp_same_address(&source, &p->address)) udp_accept(fd, p, &m, now);
    }
}

int run_udp_client(const struct sockaddr_in *address, int id, int observer)
{
    int fd = udp_socket();
    if (fd < 0) { perror("socket UDP"); return 1; }
    UdpMessage join = {.type = observer ? U_OBSERVER_JOIN : U_JOIN, .id = (uint32_t)id};
    if (udp_session(&join.session_hi, &join.session_lo) < 0) { close(fd); return 1; }
    long long start = udp_now(), last_join = -UDP_HEARTBEAT_MS;
    UdpPeer peer;
    udp_peer_init(&peer, address, &join, start);
    int configured = 0, count = 0, cycles = 0, completed = 0, result = 1;
    int state = READY, expected = U_START, got_stop = 0;
    long long deadline = 0, hungry_since = 0;
    while (!received_signal() && !output_failed()) {
        long long now = udp_now();
        if (now < 0 || start < 0) break;
        if (!configured) {
            if (now - start >= 5000) { print_log("Таймаут регистрации UDP (5 секунд).\n"); break; }
            if (now - last_join >= UDP_HEARTBEAT_MS) {
                if (udp_send(fd, address, &join) < 0) break;
                last_join = now;
            }
        } else if (now - peer.last_seen >= UDP_CLIENT_TIMEOUT_MS) {
            print_log("Клиент: heartbeat сервера отсутствует 1500 ms, работа прекращена.\n");
            break;
        }
        if (configured && !observer && (state == THINKING || state == EATING) && now >= deadline) {
            if (state == THINKING) {
                print_log("Философ %d: закончил размышление, проголодался; запросил левую вилку %d и правую %d.\n",
                          id, id, id % count + 1);
                udp_enqueue(&peer, (UdpMessage){.type = U_HUNGRY});
                hungry_since = now; state = HUNGRY;
            } else {
                completed++;
                print_log("Философ %d: закончил есть, отправляет освобождение вилок %d и %d; цикл %d/%d.\n",
                          id, id, id % count + 1, completed, cycles);
                udp_enqueue(&peer, (UdpMessage){.type = U_FINISH});
                state = READY; expected = U_CONTINUE;
            }
        }
        if (peer.failed) break;
        if (configured) udp_tick(fd, &peer, now);
        struct pollfd item = {.fd = fd, .events = POLLIN};
        if (poll(&item, 1, 10) < 0 && errno != EINTR) break;
        struct sockaddr_in source;
        UdpMessage m;
        int got = udp_receive(fd, &source, &m);
        if (got == -1) break;
        if (got != 1 || !udp_same_address(&source, address)) continue;
        now = udp_now();
        if (now < 0) break;
        if (!udp_accept(fd, &peer, &m, now)) continue;
        if (m.type == U_STOP && valid_stop(&m)) {
            result = (int)m.value;
            if (!result && (!configured || (!observer && completed != cycles))) result = 1;
            got_stop = 1;
            print_log("%s: STOP, код %d.\n", observer ? "Наблюдатель" : "Клиент", result);
            break;
        }
        if (!configured) {
            if (m.type != U_CONFIG || m.count < 2 || m.count < (unsigned)id || !m.cycles ||
                m.value > m.cycles || (observer && m.value) || m.length || m.revision) break;
            count = (int)m.count; cycles = (int)m.cycles; completed = (int)m.value;
            configured = 1;
            if (observer) print_log("Наблюдатель: подключён, философов %d, циклов %d.\n", count, cycles);
            else print_log("Философ %d: подключён, участников %d, сохранено циклов %d/%d.\n", id, count, completed, cycles);
            continue;
        }
        if (observer) {
            if (m.type != U_SNAPSHOT || print_snapshot(&m, count, cycles) < 0) break;
            continue;
        }
        if (m.count || m.cycles || m.length || m.revision) break;
        if (m.type == (unsigned)expected && state == READY && completed < cycles) {
            state = THINKING; deadline = now + m.value;
            print_log("Философ %d: начал размышление на %u ms.\n", id, m.value);
        } else if (m.type == U_EAT && state == HUNGRY && m.value) {
            state = EATING; deadline = now + m.value;
            print_log("Философ %d: получил левую вилку %d и правую %d; начал есть на %u ms, ожидание %lld ms.\n",
                      id, id, id % count + 1, m.value, now - hungry_since);
        } else break;
    }
    if (!observer && state == EATING)
        print_log("Философ %d: еда прервана, цикл не подтверждён сервером.\n", id);
    if (received_signal()) result = 128 + received_signal();
    if (output_failed()) result = 1;
    if (configured && !got_stop) leave_server(fd, &peer);
    /* После STOP остаёмся на 350 ms для повторного ACK потерянного подтверждения. */
    if (got_stop) {
        long long until = udp_now() + 350;
        while (udp_now() < until) {
            struct pollfd item = {.fd = fd, .events = POLLIN};
            if (poll(&item, 1, 10) < 0 && errno != EINTR) break;
            struct sockaddr_in source;
            UdpMessage m;
            if (udp_receive(fd, &source, &m) == 1 && udp_same_address(&source, address))
                udp_accept(fd, &peer, &m, udp_now());
        }
    }
    close(fd);
    print_log("%s: завершение (код %d).\n", observer ? "Наблюдатель" : "Клиент", result);
    return result;
}
