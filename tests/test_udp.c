#include "soft_assert.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>

/* Значение по умолчанию для редактора и сборки без параметров CMake. */
#ifndef TEST_LOG_DIRECTORY
#define TEST_LOG_DIRECTORY "tests/logs"
#endif

static int fl_err;
static const char *server_binary, *client_binary, *observer_binary;
static char directory[] = TEST_LOG_DIRECTORY "/run-XXXXXX";
static char port[16];
static int serial;

#define MAX_PROCESSES 64
#define MAX_SOCKETS 64
#define PACKET_WORDS (12 + 3 * 256)
#define PACKET_BYTES (PACKET_WORDS * 4)

enum { JOIN = 1, OBSERVER_JOIN, CONFIG, START, HUNGRY, EAT, FINISH,
       CONTINUE, STOP, SNAPSHOT, ACK, PING, PONG, LEAVE };
/* Формат проверяется независимо от udp_io.c и заголовков приложения. */
enum { MAGIC, VERSION, TYPE, ID, SESSION_HI, SESSION_LO, SEQ,
       VALUE, COUNT, CYCLES, REVISION, LENGTH, HEADER_WORDS };

typedef struct { pid_t pid; char path[sizeof(directory) + 32]; } Process;
typedef struct { uint32_t words[PACKET_WORDS]; size_t size; } Packet;
typedef struct {
  int fd, id;
  struct sockaddr_in server;
  uint32_t hi, lo, tx, rx;
} RawPeer;

static Process processes[MAX_PROCESSES];
static int process_count;
static int sockets[MAX_SOCKETS], socket_count;
static RawPeer raw_peers[8];
static int raw_count;
static uint32_t session_number;

static long long now_ms(void)
{
  struct timespec time;
  if (clock_gettime(CLOCK_MONOTONIC, &time) < 0) { SOFT_ASSERT_ERR(0); exit(1); }
  return (long long)time.tv_sec * 1000 + time.tv_nsec / 1000000;
}

static void pause_test(int milliseconds)
{
  struct timespec delay = {milliseconds / 1000, (milliseconds % 1000) * 1000000L};
  while (nanosleep(&delay, &delay) < 0 && errno == EINTR) {}
}

static int occurrences(const Process *process, const char *text)
{
  FILE *file = fopen(process->path, "r");
  if (!file) return 0;
  char line[32768];
  int count = 0;
  while (fgets(line, sizeof(line), file))
    if (strstr(line, text)) count++;
  fclose(file);
  return count;
}

static int contains(const Process *process, const char *text)
{
  return occurrences(process, text) > 0;
}

static void wait_occurrences(Process *process, const char *text, int count)
{
  long long until = now_ms() + 5000;
  while (now_ms() < until)
  {
    if (occurrences(process, text) >= count) return;
    pause_test(5);
  }
  SOFT_ASSERT_ERR(0);
  fprintf(stderr, "Не найдено '%s' (%d раз) в %s\n", text, count, process->path);
}

static void wait_text(Process *process, const char *text)
{
  wait_occurrences(process, text, 1);
}

static void close_socket(int fd)
{
  close(fd);
  for (int i = 0; i < socket_count; i++)
    if (sockets[i] == fd) sockets[i] = -1;
}

static void cleanup(void)
{
  for (int i = 0; i < process_count; i++)
    if (processes[i].pid > 0)
    {
      kill(processes[i].pid, SIGKILL);
      int status;
      while (waitpid(processes[i].pid, &status, 0) < 0 && errno == EINTR) {}
    }
  for (int i = 0; i < socket_count; i++)
    if (sockets[i] >= 0) close(sockets[i]);
  process_count = socket_count = raw_count = 0;
}

static Process *new_process(void)
{
  if (process_count == MAX_PROCESSES) { SOFT_ASSERT_ERR(0); exit(1); }
  Process *process = &processes[process_count++];
  snprintf(process->path, sizeof(process->path), "%s/%d.txt", directory, serial++);
  return process;
}

static void redirect_output(const Process *process)
{
  int out = open(process->path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (out < 0 || dup2(out, STDOUT_FILENO) < 0 || dup2(out, STDERR_FILENO) < 0) _exit(127);
  close(out);
}

static Process *launch(char *const arguments[])
{
  fflush(NULL);
  Process *process = new_process();
  process->pid = fork();
  SOFT_ASSERT_ERR(process->pid >= 0);
  if (process->pid < 0) exit(1);
  if (process->pid == 0)
  {
    redirect_output(process);
    /* Дочерним программам не нужны сокеты тестового процесса. */
    for (int i = 0; i < socket_count; i++)
      if (sockets[i] >= 0) close(sockets[i]);
    execv(arguments[0], arguments);
    _exit(127);
  }
  return process;
}

static int finish(Process *process, int timeout)
{
  long long until = now_ms() + timeout;
  int status;
  while (now_ms() < until)
  {
    pid_t result = waitpid(process->pid, &status, WNOHANG);
    if (result == process->pid)
    {
      process->pid = 0;
      if (WIFEXITED(status)) return WEXITSTATUS(status);
      if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
      return -1;
    }
    if (result < 0 && errno != EINTR) break;
    pause_test(5);
  }
  SOFT_ASSERT_ERR(0);
  fprintf(stderr, "Процесс завис: %s\n", process->path);
  if (process->pid > 0)
  {
    kill(process->pid, SIGKILL);
    while (waitpid(process->pid, &status, 0) < 0 && errno == EINTR) {}
    process->pid = 0;
  }
  return -1;
}

static void expect_code_timeout(Process *process, int expected, int timeout)
{
  int actual = finish(process, timeout);
  SOFT_ASSERT_ERR(actual == expected);
  if (actual != expected)
    fprintf(stderr, "%s: код %d, ожидался %d\n", process->path, actual, expected);
}

static void expect_code(Process *process, int expected)
{
  expect_code_timeout(process, expected, 12000);
}

static void signal_process(Process *process, int number)
{
  SOFT_ASSERT_ERR(process->pid > 0);
  if (process->pid > 0) SOFT_ASSERT_ERR(kill(process->pid, number) == 0);
}

static int local_socket(void)
{
  if (socket_count == MAX_SOCKETS) { SOFT_ASSERT_ERR(0); exit(1); }
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  SOFT_ASSERT_ERR(fd >= 0);
  if (fd < 0) exit(1);
  sockets[socket_count++] = fd;
  struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  if (bind(fd, (struct sockaddr *)&address, sizeof(address)) < 0)
  { SOFT_ASSERT_ERR(0); exit(1); }
  int flags = fcntl(fd, F_GETFL);
  SOFT_ASSERT_ERR(flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0);
  return fd;
}

static unsigned socket_port(int fd)
{
  struct sockaddr_in address;
  socklen_t length = sizeof(address);
  SOFT_ASSERT_ERR(getsockname(fd, (struct sockaddr *)&address, &length) == 0);
  return ntohs(address.sin_port);
}

static void choose_port(void)
{
  int probe = local_socket();
  snprintf(port, sizeof(port), "%u", socket_port(probe));
  close_socket(probe);
}

static Process *start_server(int count, int cycles, int think, int eat, int max_wait, int limit)
{
  choose_port();
  char numbers[6][16];
  int values[] = {count, cycles, think, eat, max_wait, limit};
  for (int i = 0; i < 6; i++) snprintf(numbers[i], sizeof(numbers[i]), "%d", values[i]);
  char *args[] = {(char *)server_binary, "127.0.0.1", port, numbers[0], numbers[1],
      numbers[2], numbers[2], numbers[3], numbers[3], numbers[4], "0", "42", "fifo", numbers[5], NULL};
  Process *server = launch(args);
  wait_text(server, "ГОТОВО");
  return server;
}

static Process *start_client_at(int id, const char *destination)
{
  char number[16];
  snprintf(number, sizeof(number), "%d", id);
  char *args[] = {(char *)client_binary, "127.0.0.1", (char *)destination, number, NULL};
  return launch(args);
}

static Process *start_client(int id) { return start_client_at(id, port); }

static Process *start_observer_at(const char *destination)
{
  char *args[] = {(char *)observer_binary, "127.0.0.1", (char *)destination, NULL};
  return launch(args);
}

static Process *start_observer(void) { return start_observer_at(port); }

static Packet frame(const RawPeer *peer, int type, uint32_t sequence)
{
  Packet packet = {.size = HEADER_WORDS * 4};
  packet.words[MAGIC] = 0x50484935;
  packet.words[VERSION] = 1;
  packet.words[TYPE] = (uint32_t)type;
  packet.words[ID] = (uint32_t)peer->id;
  packet.words[SESSION_HI] = peer->hi;
  packet.words[SESSION_LO] = peer->lo;
  packet.words[SEQ] = sequence;
  return packet;
}

static void send_bytes(int fd, const struct sockaddr_in *address, const void *data, size_t length)
{
  ssize_t sent;
  do { sent = sendto(fd, data, length, 0, (const struct sockaddr *)address, sizeof(*address)); }
  while (sent < 0 && errno == EINTR);
  SOFT_ASSERT_ERR(sent == (ssize_t)length);
}

static void send_frame(int fd, const struct sockaddr_in *address, const Packet *packet)
{
  uint32_t words[PACKET_WORDS];
  SOFT_ASSERT_ERR(packet->size <= sizeof(words) && packet->size % 4 == 0);
  if (packet->size > sizeof(words) || packet->size % 4) return;
  for (size_t i = 0; i < packet->size / 4; i++) words[i] = htonl(packet->words[i]);
  send_bytes(fd, address, words, packet->size);
}

static void send_numbered(RawPeer *peer, int type, uint32_t sequence)
{
  Packet packet = frame(peer, type, sequence);
  send_frame(peer->fd, &peer->server, &packet);
}

static void send_packet(RawPeer *peer, int type)
{
  send_numbered(peer, type, ++peer->tx);
}

static Packet receive_packet(RawPeer *peer, int type)
{
  long long until = now_ms() + 5000;
  Packet packet = {0};
  while (now_ms() < until)
  {
    send_numbered(peer, PING, 0);
    struct pollfd item = {.fd = peer->fd, .events = POLLIN};
    if (poll(&item, 1, 50) <= 0) continue;
    struct sockaddr_in source;
    socklen_t length = sizeof(source);
    ssize_t got = recvfrom(peer->fd, packet.words, sizeof(packet.words), MSG_TRUNC,
                           (struct sockaddr *)&source, &length);
    if (got < 0 && (errno == EAGAIN || errno == EINTR)) continue;
    SOFT_ASSERT_ERR(got >= HEADER_WORDS * 4 && got <= PACKET_BYTES && got % 4 == 0);
    if (got < HEADER_WORDS * 4 || got > PACKET_BYTES || got % 4) continue;
    packet.size = (size_t)got;
    for (size_t i = 0; i < packet.size / 4; i++) packet.words[i] = ntohl(packet.words[i]);
    SOFT_ASSERT_ERR(source.sin_port == peer->server.sin_port && source.sin_addr.s_addr == peer->server.sin_addr.s_addr);
    SOFT_ASSERT_ERR(packet.words[MAGIC] == 0x50484935 && packet.words[VERSION] == 1);
    SOFT_ASSERT_ERR(packet.words[ID] == (unsigned)peer->id &&
                    packet.words[SESSION_HI] == peer->hi && packet.words[SESSION_LO] == peer->lo);
    SOFT_ASSERT_ERR(packet.words[LENGTH] <= 3 * 256 &&
                    packet.size == (HEADER_WORDS + packet.words[LENGTH]) * 4);
    int received = (int)packet.words[TYPE];
    if (received == PING) send_numbered(peer, PONG, 0);
    else if (received != ACK && received != PONG)
    {
      uint32_t seq = packet.words[SEQ];
      if (!seq || seq > peer->rx + 1) continue;
      send_numbered(peer, ACK, seq);
      if (seq <= peer->rx) continue;
      peer->rx = seq;
      if (received == type) return packet;
    }
  }
  SOFT_ASSERT_ERR(0);
  fprintf(stderr, "Не получен тип %d, ID=%d\n", type, peer->id);
  return (Packet){0};
}

static void expect_packet(RawPeer *peer, int type, int value)
{
  Packet packet = receive_packet(peer, type);
  SOFT_ASSERT_ERR(packet.words[TYPE] == (unsigned)type);
  if (value >= 0) SOFT_ASSERT_ERR(packet.words[VALUE] == (unsigned)value);
}

static RawPeer *raw_client(int id)
{
  if (raw_count == 8) { SOFT_ASSERT_ERR(0); exit(1); }
  RawPeer *peer = &raw_peers[raw_count++];
  *peer = (RawPeer){.fd = local_socket(), .id = id, .hi = (uint32_t)getpid(), .lo = ++session_number,
      .server = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
                 .sin_port = htons((uint16_t)atoi(port))}};
  send_numbered(peer, id ? JOIN : OBSERVER_JOIN, 0);
  expect_packet(peer, CONFIG, 0);
  return peer;
}

static void check_history(Process *server, int count, int cycles, int require_parallel)
{
  FILE *file = fopen(server->path, "r");
  SOFT_ASSERT_ERR(file != NULL);
  if (!file) return;
  int owners[256] = {0}, completed[256] = {0}, queue[256], size = 0, parallel = 0;
  char line[32768];
  while (fgets(line, sizeof(line), file))
  {
    int id, left, right, done, target;
    if (sscanf(line, "Сервер: философ %d закончил размышление", &id) == 1 && strstr(line, "закончил размышление"))
    {
      SOFT_ASSERT_ERR(id >= 1 && id <= count && size < count);
      if (id >= 1 && id <= count && size < count) queue[size++] = id;
    }
    if (sscanf(line, "Сервер: выдал философу %d вилки %d и %d", &id, &left, &right) == 3)
    {
      SOFT_ASSERT_ERR(size > 0 && queue[0] == id);
      if (size > 0) { size--; memmove(queue, queue + 1, (size_t)size * sizeof(queue[0])); }
      SOFT_ASSERT_ERR(id >= 1 && id <= count && left == id && right == id % count + 1);
      if (id < 1 || id > count || left != id || right != id % count + 1) continue;
      SOFT_ASSERT_ERR(!owners[left - 1] && !owners[right - 1]);
      for (int i = 0; i < count; i++) if (owners[i]) parallel = 1;
      owners[left - 1] = owners[right - 1] = id;
    }
    if (sscanf(line, "Сервер: философ %d закончил есть, освободил вилки %d и %d; цикл %d/%d",
               &id, &left, &right, &done, &target) == 5)
    {
      SOFT_ASSERT_ERR(id >= 1 && id <= count && left == id && right == id % count + 1);
      if (id < 1 || id > count || left != id || right != id % count + 1) continue;
      SOFT_ASSERT_ERR(target == cycles && done == completed[id - 1] + 1);
      SOFT_ASSERT_ERR(owners[left - 1] == id && owners[right - 1] == id);
      owners[left - 1] = owners[right - 1] = 0;
      completed[id - 1] = done;
    }
    if (sscanf(line, "Сервер: философ %d отключён", &id) == 1 && strstr(line, "отключён"))
    {
      int remaining = 0;
      for (int i = 0; i < size; i++) if (queue[i] != id) queue[remaining++] = queue[i];
      size = remaining;
      for (int i = 0; i < count; i++) if (owners[i] == id) owners[i] = 0;
    }
  }
  fclose(file);
  SOFT_ASSERT_ERR(size == 0);
  for (int i = 0; i < count; i++) SOFT_ASSERT_ERR(owners[i] == 0 && completed[i] == cycles);
  if (require_parallel) SOFT_ASSERT_ERR(parallel);
}

/* Ретранслятор работает отдельным процессом, без потоков и сторонних библиотек. */
static volatile sig_atomic_t relay_stopped;
static void stop_relay(int number) { (void)number; relay_stopped = 1; }

typedef struct { uint32_t direction, type, seq; } RelayKey;
typedef struct {
  long long due;
  int fd;
  struct sockaddr_in target;
  size_t size;
  unsigned char data[PACKET_BYTES];
} DelayedPacket;
typedef struct {
  RelayKey seen[1024];
  int seen_count, delayed_count, dropped, duplicated, delayed;
  DelayedPacket pending[256];
} RelayState;

typedef struct { Process *process; char port[16]; } Relay;
static int relay_dropped, relay_duplicated, relay_delayed;

static int run_relay(int front, int back, struct sockaddr_in server)
{
  RelayState *state = calloc(1, sizeof(*state));
  if (!state) return 1;
  struct sigaction action = {0};
  action.sa_handler = stop_relay;
  sigemptyset(&action.sa_mask);
  if (sigaction(SIGTERM, &action, NULL) < 0) { free(state); return 1; }
  struct sockaddr_in client = {0};
  int result = 0;
  while (!relay_stopped)
  {
    struct pollfd items[] = {{.fd = front, .events = POLLIN}, {.fd = back, .events = POLLIN}};
    int ready = poll(items, 2, 5);
    if (ready < 0 && errno != EINTR) { result = 1; break; }
    for (int direction = 0; direction < 2; direction++)
    {
      if (!(items[direction].revents & POLLIN)) continue;
      unsigned char data[PACKET_BYTES];
      struct sockaddr_in source;
      socklen_t length = sizeof(source);
      ssize_t got = recvfrom(items[direction].fd, data, sizeof(data), MSG_TRUNC,
                             (struct sockaddr *)&source, &length);
      if (got < 0 && (errno == EAGAIN || errno == EINTR)) continue;
      if (got < HEADER_WORDS * 4 || got > PACKET_BYTES || got % 4) { result = 1; break; }
      if (!direction) client = source;
      if (direction && !client.sin_port) continue;
      int out = direction ? front : back;
      struct sockaddr_in target = direction ? client : server;
      uint32_t header[HEADER_WORDS];
      memcpy(header, data, sizeof(header));
      RelayKey key = {(uint32_t)direction, ntohl(header[TYPE]), ntohl(header[SEQ])};
      int found = 0;
      for (int i = 0; i < state->seen_count; i++)
        if (state->seen[i].direction == key.direction && state->seen[i].type == key.type &&
            state->seen[i].seq == key.seq) { found = 1; break; }
      /* Первая передача каждого номера и первая ACK намеренно теряются. */
      if (!found)
      {
        if (state->seen_count == 1024) { result = 1; break; }
        state->seen[state->seen_count++] = key;
        state->dropped++;
        continue;
      }
      send_bytes(out, &target, data, (size_t)got);
      if (key.type != PING && key.type != PONG)
      {
        send_bytes(out, &target, data, (size_t)got);
        state->duplicated++;
        if (state->delayed_count == 256) { result = 1; break; }
        DelayedPacket *delayed = &state->pending[state->delayed_count++];
        *delayed = (DelayedPacket){.due = now_ms() + 180, .fd = out, .target = target, .size = (size_t)got};
        memcpy(delayed->data, data, (size_t)got);
        state->delayed++;
      }
    }
    if (result) break;
    long long now = now_ms();
    for (int i = 0; i < state->delayed_count;)
    {
      DelayedPacket *delayed = &state->pending[i];
      if (delayed->due > now) { i++; continue; }
      send_bytes(delayed->fd, &delayed->target, delayed->data, delayed->size);
      state->pending[i] = state->pending[--state->delayed_count];
    }
  }
  dprintf(1, "Сеть: потеряно %d, дублировано %d, задержано %d.\n",
          state->dropped, state->duplicated, state->delayed);
  free(state);
  return result || fl_err ? 1 : 0;
}

static Relay start_relay(void)
{
  int front = local_socket(), back = local_socket();
  Relay relay = {.process = new_process()};
  snprintf(relay.port, sizeof(relay.port), "%u", socket_port(front));
  struct sockaddr_in server = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
                               .sin_port = htons((uint16_t)atoi(port))};
  fflush(NULL);
  relay.process->pid = fork();
  SOFT_ASSERT_ERR(relay.process->pid >= 0);
  if (relay.process->pid < 0) exit(1);
  if (relay.process->pid == 0)
  {
    redirect_output(relay.process);
    for (int i = 0; i < socket_count; i++)
      if (sockets[i] >= 0 && sockets[i] != front && sockets[i] != back) close(sockets[i]);
    fl_err = 0;
    _exit(run_relay(front, back, server));
  }
  close_socket(front); close_socket(back);
  return relay;
}

static void test_two_philosophers(void)
{
  Process *server = start_server(2, 4, 10, 30, 10000, 20000);
  Process *first = start_client(1), *second = start_client(2);
  expect_code(server, 0); expect_code(first, 0); expect_code(second, 0);
  SOFT_ASSERT_ERR(contains(first, "цикл 4/4") && contains(second, "цикл 4/4"));
  check_history(server, 2, 4, 0);
}

static void test_five_philosophers_and_observer(void)
{
  Process *server = start_server(5, 3, 10, 30, 10000, 20000);
  Process *observer = start_observer();
  wait_text(observer, "подключён");
  Process *clients[5];
  for (int i = 0; i < 5; i++) clients[i] = start_client(i + 1);
  expect_code(server, 0);
  for (int i = 0; i < 5; i++) expect_code(clients[i], 0);
  expect_code(observer, 0);
  SOFT_ASSERT_ERR(contains(observer, "P5=завершил(3/3)") && contains(observer, "F5=свободна"));
  check_history(server, 5, 3, 0);
}

static void test_parallel_and_reordered_requests(void)
{
  Process *server = start_server(4, 1, 0, 200, 10000, 20000);
  RawPeer *peers[4];
  for (int i = 0; i < 4; i++) peers[i] = raw_client(i + 1);
  for (int i = 0; i < 4; i++) expect_packet(peers[i], START, 0);
  /* Будущий FINISH не должен обойти HUNGRY с номером 1. */
  send_numbered(peers[0], FINISH, 2);
  for (int i = 0; i < 4; i += 2)
  {
    send_packet(peers[i], HUNGRY);
    expect_packet(peers[i], EAT, 200);
  }
  wait_text(server, "выдал философу 3");
  for (int i = 1; i < 4; i += 2) send_packet(peers[i], HUNGRY);
  pause_test(210);
  for (int i = 0; i < 4; i += 2) send_packet(peers[i], FINISH);
  for (int i = 1; i < 4; i += 2) expect_packet(peers[i], EAT, 200);
  pause_test(210);
  for (int i = 1; i < 4; i += 2) send_packet(peers[i], FINISH);
  for (int i = 0; i < 4; i++) expect_packet(peers[i], STOP, 0);
  expect_code(server, 0);
  check_history(server, 4, 1, 1);
}

static void test_packet_loss_duplicates_and_late_copies(void)
{
  Process *server = start_server(5, 2, 10, 30, 15000, 30000);
  Relay relays[6];
  for (int i = 0; i < 6; i++) relays[i] = start_relay();
  Process *observer = start_observer_at(relays[5].port);
  wait_text(observer, "подключён");
  Process *clients[5];
  for (int i = 0; i < 5; i++) clients[i] = start_client_at(i + 1, relays[i].port);
  expect_code_timeout(server, 0, 35000);
  for (int i = 0; i < 5; i++) expect_code(clients[i], 0);
  expect_code(observer, 0);
  check_history(server, 5, 2, 0);
  SOFT_ASSERT_ERR(contains(observer, "P5=завершил(2/2)"));
  relay_dropped = relay_duplicated = relay_delayed = 0;
  for (int i = 0; i < 6; i++)
  {
    signal_process(relays[i].process, SIGTERM);
    expect_code(relays[i].process, 0);
    FILE *file = fopen(relays[i].process->path, "r");
    SOFT_ASSERT_ERR(file != NULL);
    if (!file) continue;
    int dropped = 0, duplicated = 0, delayed = 0;
    int fields = fscanf(file, "Сеть: потеряно %d, дублировано %d, задержано %d.", &dropped, &duplicated, &delayed);
    fclose(file);
    SOFT_ASSERT_ERR(fields == 3 && dropped > 5 && duplicated > 5 && delayed > 5);
    relay_dropped += dropped; relay_duplicated += duplicated; relay_delayed += delayed;
  }
  printf("  Сетевые сбои: потеряно %d, дублировано %d, задержано %d.\n",
          relay_dropped, relay_duplicated, relay_delayed);
}

static void test_multiple_observers_and_reconnect(void)
{
  Process *server = start_server(5, 4, 10, 100, 10000, 20000);
  Process *observers[3], *clients[5];
  for (int i = 0; i < 3; i++)
  {
    observers[i] = start_observer();
    wait_text(observers[i], "подключён");
  }
  for (int i = 0; i < 5; i++) clients[i] = start_client(i + 1);
  wait_text(observers[0], "=ест");
  signal_process(observers[0], SIGTERM); expect_code(observers[0], 143);
  Process *replacement = start_observer();
  wait_text(replacement, "снимок");
  expect_code(server, 0);
  for (int i = 0; i < 5; i++) expect_code(clients[i], 0);
  for (int i = 1; i < 3; i++)
  {
    expect_code(observers[i], 0);
    SOFT_ASSERT_ERR(contains(observers[i], "P5=завершил(4/4)"));
  }
  expect_code(replacement, 0);
  SOFT_ASSERT_ERR(contains(replacement, "P5=завершил(4/4)"));
  check_history(server, 5, 4, 0);
}

static void test_crash_during_eating_and_resume_progress(void)
{
  Process *server = start_server(2, 3, 10, 300, 10000, 15000);
  Process *first = start_client(1), *second = start_client(2);
  wait_text(server, "философ 1 закончил есть");
  wait_occurrences(first, "начал есть", 2);
  SOFT_ASSERT_ERR(occurrences(first, "начал есть") == 2);
  signal_process(first, SIGKILL); expect_code(first, 137);
  wait_text(server, "философ 1 отключён");
  SOFT_ASSERT_ERR(contains(server, "завершено циклов 1, обе вилки освобождены"));
  Process *replacement = start_client(1);
  wait_text(replacement, "сохранено циклов 1/3");
  expect_code(server, 0); expect_code(second, 0); expect_code(replacement, 0);
  check_history(server, 2, 3, 0);
}

static void test_graceful_leave_before_start(void)
{
  Process *server = start_server(2, 1, 10, 30, 10000, 20000);
  Process *first = start_client(1);
  wait_text(first, "подключён");
  signal_process(first, SIGINT); expect_code(first, 130);
  wait_text(server, "философ 1 отключён (LEAVE)");
  Process *second = start_client(2);
  wait_text(second, "подключён");
  pause_test(100);
  SOFT_ASSERT_ERR(!contains(second, "начал размышление"));
  Process *replacement = start_client(1);
  expect_code(server, 0); expect_code(second, 0); expect_code(replacement, 0);
  check_history(server, 2, 1, 0);
}

static void test_duplicate_id(void)
{
  Process *server = start_server(2, 1, 10, 30, 10000, 20000);
  Process *first = start_client(1);
  wait_text(first, "подключён");
  expect_code(start_client(1), 1);
  Process *second = start_client(2);
  expect_code(server, 0); expect_code(first, 0); expect_code(second, 0);
  check_history(server, 2, 1, 0);
}

static void test_invalid_and_foreign_datagrams(void)
{
  Process *server = start_server(2, 1, 100, 30, 10000, 20000);
  RawPeer *first = raw_client(1);
  send_bytes(first->fd, &first->server, "", 0);
  send_bytes(first->fd, &first->server, "bad", 3);
  char too_large[4000] = {0};
  send_bytes(first->fd, &first->server, too_large, sizeof(too_large));
  Packet packet = frame(first, JOIN, 0);
  packet.words[ID] = 999; send_frame(first->fd, &first->server, &packet);
  packet.words[ID] = 0; send_frame(first->fd, &first->server, &packet);
  packet.words[ID] = 2;
  packet.words[LENGTH] = 1; packet.words[HEADER_WORDS] = 1; packet.size += 4;
  send_frame(first->fd, &first->server, &packet);
  packet = frame(first, JOIN, 0); packet.words[ID] = 2;
  packet.words[VERSION] = 99; send_frame(first->fd, &first->server, &packet);
  packet.words[VERSION] = 1; packet.words[LENGTH] = 1;
  send_frame(first->fd, &first->server, &packet);
  /* Правильная сессия с другого адреса и другая сессия с прежнего адреса. */
  int foreign = local_socket();
  packet = frame(first, FINISH, 1);
  send_frame(foreign, &first->server, &packet); close_socket(foreign);
  packet.words[SESSION_LO] ^= 0xabcdef;
  send_frame(first->fd, &first->server, &packet);
  Process *second = start_client(2);
  expect_packet(first, START, 100);
  pause_test(110);
  send_packet(first, HUNGRY); expect_packet(first, EAT, 30);
  pause_test(40);
  send_packet(first, FINISH); expect_packet(first, STOP, 0);
  expect_code(server, 0); expect_code(second, 0);
  check_history(server, 2, 1, 0);
}

static void test_early_finish(void)
{
  Process *server = start_server(2, 1, 0, 1000, 10000, 20000);
  RawPeer *first = raw_client(1);
  Process *second = start_client(2);
  expect_packet(first, START, 0);
  send_packet(first, HUNGRY); expect_packet(first, EAT, 1000);
  send_packet(first, FINISH);
  wait_text(server, "недопустимый переход протокола");
  SOFT_ASSERT_ERR(!contains(server, "философ 1 закончил есть"));
  Process *replacement = start_client(1);
  expect_code(server, 0); expect_code(second, 0); expect_code(replacement, 0);
  check_history(server, 2, 1, 0);
}

static void test_time_limit(void)
{
  Process *server = start_server(2, 3, 1000, 30, 10000, 150);
  Process *observer = start_observer();
  wait_text(observer, "подключён");
  Process *first = start_client(1), *second = start_client(2);
  expect_code(server, 2); expect_code(first, 2); expect_code(second, 2); expect_code(observer, 2);
  SOFT_ASSERT_ERR(contains(server, "лимит времени"));
}

static void test_wait_limit(void)
{
  Process *server = start_server(2, 3, 0, 1000, 100, 20000);
  Process *first = start_client(1), *second = start_client(2);
  expect_code(server, 2); expect_code(first, 2); expect_code(second, 2);
}

static void test_server_signals(void)
{
  int signals[] = {SIGINT, SIGTERM};
  for (int kind = 0; kind < 2; kind++)
  {
    Process *server = start_server(5, 3, 10, 1000, 10000, 20000);
    Process *observers[2], *clients[5];
    for (int i = 0; i < 2; i++)
    {
      observers[i] = start_observer();
      wait_text(observers[i], "подключён");
    }
    for (int i = 0; i < 5; i++) clients[i] = start_client(i + 1);
    wait_text(server, "выдал философу");
    signal_process(server, signals[kind]);
    int code = 128 + signals[kind];
    expect_code(server, code);
    for (int i = 0; i < 5; i++) expect_code(clients[i], code);
    for (int i = 0; i < 2; i++)
    {
      expect_code(observers[i], code);
      SOFT_ASSERT_ERR(contains(observers[i], "F5=свободна") && contains(observers[i], "остановлен"));
    }
    cleanup();
  }
}

static void test_server_sigkill(void)
{
  Process *server = start_server(2, 3, 10, 5000, 10000, 20000);
  Process *observer = start_observer();
  wait_text(observer, "подключён");
  Process *first = start_client(1), *second = start_client(2);
  wait_text(server, "выдал философу");
  signal_process(server, SIGKILL); expect_code(server, 137);
  expect_code(first, 1); expect_code(second, 1); expect_code(observer, 1);
  SOFT_ASSERT_ERR(contains(first, "heartbeat сервера отсутствует"));
  SOFT_ASSERT_ERR(contains(second, "heartbeat сервера отсутствует"));
  SOFT_ASSERT_ERR(contains(observer, "heartbeat сервера отсутствует"));
}

static void test_absent_server_and_invalid_arguments(void)
{
  choose_port();
  Process *first = start_client(1), *observer = start_observer();
  expect_code(first, 1); expect_code(observer, 1);
  SOFT_ASSERT_ERR(contains(first, "Таймаут регистрации") && contains(observer, "Таймаут регистрации"));
  char *server_args[][5] = {{"127.0.0.1", "0", NULL}, {"invalid", "1234", NULL},
      {"127.0.0.1", "65536", NULL}, {"127.0.0.1", "1234", "1", NULL},
      {"127.0.0.1", "1234", "257", NULL}, {"127.0.0.1", "1234", "-1", NULL},
      {"127.0.0.1", "1234", "2", "0", NULL}};
  for (int i = 0; i < 7; i++)
  {
    char *args[] = {(char *)server_binary, server_args[i][0], server_args[i][1],
                   server_args[i][2], server_args[i][3], NULL};
    expect_code(launch(args), 1);
  }
  char *invalid[] = {"0", "257", "1x"};
  for (int i = 0; i < 3; i++)
  {
    char *args[] = {(char *)client_binary, "127.0.0.1", "1234", invalid[i], NULL};
    expect_code(launch(args), 1);
  }
  char *args[] = {(char *)observer_binary, "127.0.0.1", "1234", "extra", NULL};
  expect_code(launch(args), 1);
  const char *binaries[] = {server_binary, client_binary, observer_binary};
  for (int i = 0; i < 3; i++)
  {
    char *help[] = {(char *)binaries[i], "--help", NULL};
    expect_code(launch(help), 0);
  }
}

static void test_largest_snapshot_and_observer_limit(void)
{
  Process *server = start_server(256, 3, 10, 30, 10000, 20000);
  Process *observers[32];
  for (int i = 0; i < 32; i++) observers[i] = start_observer();
  for (int i = 0; i < 32; i++) wait_text(observers[i], "P256=отключён/ожидает");
  expect_code(start_observer(), 1);
  signal_process(server, SIGTERM); expect_code(server, 143);
  for (int i = 0; i < 32; i++) expect_code(observers[i], 143);
}

static void test_missing_philosophers(void)
{
  Process *server = start_server(2, 3, 10, 30, 10000, 20000);
  Process *observer = start_observer(), *first = start_client(1);
  expect_code_timeout(server, 1, 66000);
  expect_code(observer, 1); expect_code(first, 1);
  SOFT_ASSERT_ERR(contains(server, "не все философы подключились за 60 секунд"));
}

static void test_old_session_after_reconnect(void)
{
  Process *server = start_server(2, 2, 0, 100, 10000, 20000);
  RawPeer *old = raw_client(1);
  Process *second = start_client(2);
  expect_packet(old, START, 0);
  send_packet(old, HUNGRY); expect_packet(old, EAT, 100);
  pause_test(110);
  send_packet(old, FINISH); expect_packet(old, CONTINUE, 0);
  send_packet(old, HUNGRY); expect_packet(old, EAT, 100);
  send_packet(old, LEAVE);
  wait_text(server, "философ 1 отключён (LEAVE)");
  Process *replacement = start_client(1);
  wait_text(replacement, "сохранено циклов 1/2");
  send_numbered(old, FINISH, 4);
  send_numbered(old, HUNGRY, 3);
  send_numbered(old, JOIN, 0);
  expect_code(server, 0); expect_code(second, 0); expect_code(replacement, 0);
  check_history(server, 2, 2, 0);
}

static void test_unresponsive_observer(void)
{
  Process *server = start_server(2, 2, 10, 900, 10000, 20000);
  raw_client(0); /* После CONFIG больше не читает и не подтверждает сообщения. */
  Process *first = start_client(1), *second = start_client(2);
  wait_text(server, "наблюдатель отключён (таймаут)");
  expect_code(server, 0); expect_code(first, 0); expect_code(second, 0);
  check_history(server, 2, 2, 0);
}

int main(int argc, char **argv)
{
  if (argc != 4) { fprintf(stderr, "Нужны пути SERVER CLIENT OBSERVER\n"); return 1; }
  server_binary = argv[1]; client_binary = argv[2]; observer_binary = argv[3];
  if (mkdir(TEST_LOG_DIRECTORY, 0700) < 0 && errno != EEXIST)
  { perror("mkdir logs"); return 1; }
  if (!mkdtemp(directory)) { perror("mkdtemp"); return 1; }
  atexit(cleanup);
  void (*tests[])(void) = {test_two_philosophers, test_five_philosophers_and_observer,
      test_parallel_and_reordered_requests, test_packet_loss_duplicates_and_late_copies,
      test_multiple_observers_and_reconnect, test_crash_during_eating_and_resume_progress,
      test_graceful_leave_before_start, test_duplicate_id, test_invalid_and_foreign_datagrams,
      test_early_finish, test_time_limit, test_wait_limit, test_server_signals, test_server_sigkill,
      test_absent_server_and_invalid_arguments, test_largest_snapshot_and_observer_limit,
      test_missing_philosophers, test_old_session_after_reconnect, test_unresponsive_observer};
  printf("Логи процессов: %s\n", directory);
  for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++)
  {
    int before = fl_err;
    int first_log = serial;
    tests[i]();
    cleanup();
    printf("Тест %zu: %s\n", i + 1, fl_err == before ? "OK" : "FAIL");
    printf("  Логи процессов: %d.txt..%d.txt\n", first_log, serial - 1);
    fflush(stdout);
  }
  printf("Ошибок: %d. Вывод процессов: %s\n", fl_err, directory);
  return fl_err ? 1 : 0;
}
