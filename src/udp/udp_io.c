#include "udp_philosophers.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

long long udp_now(void)
{
    struct timespec time;
    if (clock_gettime(CLOCK_MONOTONIC, &time) < 0) return -1;
    return (long long)time.tv_sec * 1000 + time.tv_nsec / 1000000;
}

int udp_address(const char *ip, const char *port, struct sockaddr_in *address)
{
    char *end;
    errno = 0;
    long number = strtol(port, &end, 10);
    if (*port < '0' || *port > '9' || *end || errno || number < 1 || number > 65535)
        return -1;
    memset(address, 0, sizeof(*address));
    address->sin_family = AF_INET;
    address->sin_port = htons((uint16_t)number);
    return inet_pton(AF_INET, ip, &address->sin_addr) == 1 ? 0 : -1;
}

int udp_socket(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

int udp_same_address(const struct sockaddr_in *a, const struct sockaddr_in *b)
{
    return a->sin_family == b->sin_family && a->sin_port == b->sin_port &&
           a->sin_addr.s_addr == b->sin_addr.s_addr;
}

int udp_session(uint32_t *hi, uint32_t *lo)
{
    uint32_t words[2];
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) return -1;
    size_t used = 0;
    while (used < sizeof(words)) {
        ssize_t got = read(fd, (char *)words + used, sizeof(words) - used);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) { close(fd); return -1; }
        used += (size_t)got;
    }
    close(fd);
    *hi = words[0]; *lo = words[1];
    if (!*hi && !*lo) *lo = 1;
    return 0;
}

int udp_send(int fd, const struct sockaddr_in *address, const UdpMessage *m)
{
    if (m->length > UDP_PAYLOAD_WORDS) return -1;
    uint32_t words[UDP_HEADER_WORDS + UDP_PAYLOAD_WORDS] = {
        UDP_MAGIC, UDP_VERSION, m->type, m->id, m->session_hi, m->session_lo,
        m->seq, m->value, m->count, m->cycles, m->revision, m->length
    };
    memcpy(words + UDP_HEADER_WORDS, m->payload, m->length * sizeof(uint32_t));
    size_t size = (UDP_HEADER_WORDS + m->length) * sizeof(uint32_t);
    for (size_t i = 0; i < UDP_HEADER_WORDS + m->length; i++) words[i] = htonl(words[i]);
    ssize_t sent = sendto(fd, words, size, 0, (const struct sockaddr *)address, sizeof(*address));
    if (sent == (ssize_t)size) return 0;
    /* Потерю и временную недоступность исправит следующий повтор. */
    if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ||
                     errno == ENOBUFS || errno == ECONNREFUSED)) return 0;
    return -1;
}

int udp_receive(int fd, struct sockaddr_in *address, UdpMessage *m)
{
    uint32_t words[UDP_HEADER_WORDS + UDP_PAYLOAD_WORDS];
    socklen_t address_size = sizeof(*address);
    /* MSG_TRUNC позволяет отвергнуть и слишком длинную дейтаграмму целиком. */
    ssize_t got = recvfrom(fd, words, sizeof(words), MSG_TRUNC,
                           (struct sockaddr *)address, &address_size);
    if (got < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? 0 : -1;
    if (got < UDP_HEADER_WORDS * 4 || got > (ssize_t)sizeof(words) || got % 4) return -2;
    for (int i = 0; i < got / 4; i++) words[i] = ntohl(words[i]);
    if (words[0] != UDP_MAGIC || words[1] != UDP_VERSION ||
        words[2] < U_JOIN || words[2] > U_LEAVE || words[3] > MAX_PHILOSOPHERS ||
        (!words[4] && !words[5]) || words[11] > UDP_PAYLOAD_WORDS ||
        got != (ssize_t)((UDP_HEADER_WORDS + words[11]) * 4) ||
        words[7] > INT_MAX || words[8] > MAX_PHILOSOPHERS || words[9] > INT_MAX)
        return -2;
    *m = (UdpMessage){.type = words[2], .id = words[3], .session_hi = words[4],
        .session_lo = words[5], .seq = words[6], .value = words[7], .count = words[8],
        .cycles = words[9], .revision = words[10], .length = words[11]};
    memcpy(m->payload, words + UDP_HEADER_WORDS, m->length * sizeof(uint32_t));
    return 1;
}

void udp_peer_init(UdpPeer *p, const struct sockaddr_in *address,
                   const UdpMessage *join, long long now)
{
    memset(p, 0, sizeof(*p));
    p->active = 1; p->address = *address; p->id = join->id;
    p->session_hi = join->session_hi; p->session_lo = join->session_lo;
    p->last_seen = now; p->last_send = -UDP_RETRY_MS;
}

int udp_enqueue(UdpPeer *p, UdpMessage m)
{
    /* Можно заменить только ещё не отправленный последний снимок. */
    if (m.type == U_SNAPSHOT && p->size > 1) {
        int tail = (p->head + p->size - 1) % UDP_QUEUE_SIZE;
        if (p->queue[tail].type == U_SNAPSHOT) {
            m.seq = p->queue[tail].seq;
            m.id = p->id; m.session_hi = p->session_hi; m.session_lo = p->session_lo;
            p->queue[tail] = m;
            return 0;
        }
    }
    if (p->size == UDP_QUEUE_SIZE || p->tx_seq == UINT32_MAX) { p->failed = 1; return -1; }
    m.seq = ++p->tx_seq;
    m.id = p->id; m.session_hi = p->session_hi; m.session_lo = p->session_lo;
    p->queue[(p->head + p->size) % UDP_QUEUE_SIZE] = m;
    p->size++;
    return 0;
}

void udp_control(int fd, const UdpPeer *p, int type, uint32_t seq)
{
    UdpMessage m = {.type = (uint32_t)type, .id = p->id, .session_hi = p->session_hi,
                    .session_lo = p->session_lo, .seq = seq};
    udp_send(fd, &p->address, &m);
}

int udp_accept(int fd, UdpPeer *p, const UdpMessage *m, long long now)
{
    if (m->id != p->id || m->session_hi != p->session_hi || m->session_lo != p->session_lo)
        return 0;
    if (m->type == U_ACK || m->type == U_PING || m->type == U_PONG) {
        if (m->value || m->count || m->cycles || m->revision || m->length ||
            (m->type != U_ACK && m->seq)) return 0;
        p->last_seen = now;
        if (m->type == U_ACK && p->size && m->seq == p->queue[p->head].seq) {
            p->head = (p->head + 1) % UDP_QUEUE_SIZE;
            p->size--;
            p->last_send = -UDP_RETRY_MS;
        }
        if (m->type == U_PING) udp_control(fd, p, U_PONG, 0);
        return 0;
    }
    if (!m->seq) return 0;
    p->last_seen = now;
    if (m->seq <= p->rx_seq) { udp_control(fd, p, U_ACK, m->seq); return 0; }
    if (m->seq != p->rx_seq + 1) return 0;
    p->rx_seq = m->seq;
    udp_control(fd, p, U_ACK, m->seq);
    return 1;
}

void udp_tick(int fd, UdpPeer *p, long long now)
{
    if (!p->active) return;
    if (p->size && now - p->last_send >= UDP_RETRY_MS) {
        if (udp_send(fd, &p->address, &p->queue[p->head]) < 0) p->failed = 1;
        p->last_send = now;
    }
    if (now - p->last_ping >= UDP_HEARTBEAT_MS) {
        udp_control(fd, p, U_PING, 0);
        p->last_ping = now;
    }
}
