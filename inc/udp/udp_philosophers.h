#ifndef UDP_PHILOSOPHERS_H
#define UDP_PHILOSOPHERS_H

#include "philosophers.h"
#include <netinet/in.h>
#include <stdint.h>

#define UDP_MAGIC 0x50484935u
#define UDP_VERSION 1u
#define UDP_HEADER_WORDS 12
#define UDP_PAYLOAD_WORDS (3 * MAX_PHILOSOPHERS)
#define UDP_QUEUE_SIZE 8
#define UDP_RETRY_MS 100
#define UDP_HEARTBEAT_MS 250
#define UDP_CLIENT_TIMEOUT_MS 1500
#define UDP_LEASE_MS 3000
#define UDP_JOIN_TIMEOUT_MS 60000
#define UDP_MAX_OBSERVERS 32

enum { U_JOIN = 1, U_OBSERVER_JOIN, U_CONFIG, U_START, U_HUNGRY, U_EAT,
       U_FINISH, U_CONTINUE, U_STOP, U_SNAPSHOT, U_ACK, U_PING, U_PONG, U_LEAVE };
enum { UNJOINED, READY, THINKING, HUNGRY, EATING, DONE, STOPPED };

/* Каждое сообщение - одна дейтаграмма. На проводе только uint32_t в network order */
typedef struct {
    uint32_t type, id, session_hi, session_lo, seq;
    uint32_t value, count, cycles, revision, length;
    uint32_t payload[UDP_PAYLOAD_WORDS];
} UdpMessage;

typedef struct {
    int active, failed;
    struct sockaddr_in address;
    uint32_t id, session_hi, session_lo, rx_seq, tx_seq;
    UdpMessage queue[UDP_QUEUE_SIZE];
    int head, size;
    long long last_seen, last_send, last_ping;
} UdpPeer;

long long udp_now(void);
int udp_address(const char *ip, const char *port, struct sockaddr_in *address);
int udp_socket(void);
int udp_same_address(const struct sockaddr_in *a, const struct sockaddr_in *b);
int udp_session(uint32_t *hi, uint32_t *lo);
int udp_send(int fd, const struct sockaddr_in *address, const UdpMessage *message);
/* 1 дейтаграмма, 0 пока нет, -1 ошибка сокета, -2 неверный пакет. */
int udp_receive(int fd, struct sockaddr_in *address, UdpMessage *message);
void udp_peer_init(UdpPeer *peer, const struct sockaddr_in *address,
                   const UdpMessage *join, long long now);
int udp_enqueue(UdpPeer *peer, UdpMessage message);
void udp_control(int fd, const UdpPeer *peer, int type, uint32_t seq);
/* 1 новое сообщение, 0 ACK/повтор/служебный пакет. */
int udp_accept(int fd, UdpPeer *peer, const UdpMessage *message, long long now);
void udp_tick(int fd, UdpPeer *peer, long long now);
int run_udp_server(const struct sockaddr_in *address, const Parameters *parameters);
int run_udp_client(const struct sockaddr_in *address, int id, int observer);

#endif
