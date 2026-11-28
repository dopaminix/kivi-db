#include "connect.h"
#include "log.h"
#include "sync.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define PEER_TIMEOUT_S 2       /* connect, send and reply timeout on peer sockets */
#define MAX_BACKOFF_S 30       /* reconnect delays: ~1, 2, 4, 8, 16, 30, 30, ... seconds */
#define CHECK_INTERVAL_MS 1000 /* how often an idle connection is checked and pending writes resent */

static const Config *cfg;
static Peer peers[MAX_NODES];
static bool started[MAX_NODES];
static int num_peers;

int peer_count(void) { return num_peers; }
Peer *peer_at(int i) { return &peers[i]; }

bool is_node_ip(const char *ip) {
  for (int i = 0; i < cfg->num_nodes; i++) {
    if (strcmp(cfg->nodes[i].ip, ip) == 0) return true;
  }
  return false;
}

/* Compares in time independent of where the strings differ, so the key can't be guessed byte by byte. */
static bool keys_equal(const char *given, const char *secret) {
  size_t lg = strlen(given), ls = strlen(secret);
  unsigned diff = lg != ls;
  for (size_t i = 0; i < ls; i++) diff |= (unsigned char)(i < lg ? given[i] : 0) ^ (unsigned char)secret[i];
  return diff == 0;
}

bool peer_auth_ok(const char *ip, const char *key) {
  if (cfg->cluster_key[0]) return key && keys_equal(key, cfg->cluster_key);
  return is_node_ip(ip);
}

/* Caller holds p->lock. */
static void mark_down(Peer *p, const char *why) {
  if (p->fd >= 0) close(p->fd);
  p->fd = -1;
  if (p->state != PEER_DOWN) log_message("Lost connection to peer %s: %s\n", p->addr.addr, why);
  p->state = PEER_DOWN;
  pthread_cond_signal(&p->wake); /* its thread reconnects */
}

bool peer_request(Peer *p, const char *line, bool require_up) {
  char reply[MAX_LINE_LEN + 1];
  bool ok = false;

  pthread_mutex_lock(&p->lock);
  if (p->fd < 0 || (require_up && p->state != PEER_UP)) {
    pthread_mutex_unlock(&p->lock);
    return false;
  }
  if (!send_all(p->fd, line, strlen(line))) {
    mark_down(p, "send failed");
  } else {
    int rc = read_line(&p->reader, reply, sizeof(reply));
    if (rc == LINE_OK && strcmp(reply, "OK") == 0) {
      ok = true;
    } else if (rc == LINE_OK) {
      log_message("Peer %s replied: %s\n", p->addr.addr, reply);
      mark_down(p, "unexpected reply");
    } else {
      mark_down(p, rc == LINE_EOF ? "connection closed" : "no reply in time");
    }
  }
  pthread_mutex_unlock(&p->lock);
  return ok;
}

/* Connects, reads the welcome banner and identifies as a peer. Returns the socket or -1.
 * Uses p->reader without the lock: nobody else touches it while the peer is down. */
static int dial(Peer *p, char *why, size_t why_len) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    snprintf(why, why_len, "socket: %s", strerror(errno));
    return -1;
  }
  set_io_timeout(fd, PEER_TIMEOUT_S);
  set_nodelay(fd);

  if (cfg->self >= 0) {
    /* send from our own configured address, which is how peers recognise us without a cluster_key;
       if the address isn't on this machine, bind fails and the kernel picks one */
    struct sockaddr_in local = {.sin_family = AF_INET, .sin_port = 0};
    inet_pton(AF_INET, cfg->nodes[cfg->self].ip, &local.sin_addr);
    (void)bind(fd, (struct sockaddr *)&local, sizeof(local));
  }

  struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(p->addr.port)};
  inet_pton(AF_INET, p->addr.ip, &addr.sin_addr);
  if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    snprintf(why, why_len, "%s", strerror(errno));
    close(fd);
    return -1;
  }

  line_reader_init(&p->reader, fd);
  char line[MAX_LINE_LEN + 1];
  char hello[MAX_SECRET_LEN + 16] = "PEER\r\n";
  if (cfg->cluster_key[0]) snprintf(hello, sizeof(hello), "PEER %s\r\n", cfg->cluster_key);

  if (read_line(&p->reader, line, sizeof(line)) != LINE_OK) { /* the banner */
    snprintf(why, why_len, "no welcome banner");
  } else if (!send_str(fd, hello) || read_line(&p->reader, line, sizeof(line)) != LINE_OK) {
    snprintf(why, why_len, "handshake failed");
  } else if (strcmp(line, "OK") != 0) {
    snprintf(why, why_len, "refused: %.100s", line);
  } else {
    return fd;
  }
  close(fd);
  return -1;
}

static void wait_ms(Peer *p, long ms) {
  struct timespec deadline;
  clock_gettime(CLOCK_REALTIME, &deadline);
  deadline.tv_sec += ms / 1000;
  deadline.tv_nsec += (ms % 1000) * 1000000L;
  if (deadline.tv_nsec >= 1000000000L) {
    deadline.tv_sec++;
    deadline.tv_nsec -= 1000000000L;
  }
  pthread_mutex_lock(&p->lock);
  if (!atomic_load(&server_stopping)) pthread_cond_timedwait(&p->wake, &p->lock, &deadline);
  pthread_mutex_unlock(&p->lock);
}

typedef struct {
  int backoff_s;
  int attempts;
  unsigned seed;
} Backoff;

static void back_off(Peer *p, Backoff *b, const char *why) {
  b->attempts++;
  /* 0.5x to 1.5x the backoff, so nodes that restarted together don't retry in lockstep */
  long delay_ms = b->backoff_s * 500L + (long)(rand_r(&b->seed) % (unsigned)(b->backoff_s * 1000));
  if (b->backoff_s < MAX_BACKOFF_S || b->attempts % 10 == 0) {
    log_message("Cannot reach peer %s (%s); retrying in %.1f s\n", p->addr.addr, why, delay_ms / 1000.0);
  }
  wait_ms(p, delay_ms);
  b->backoff_s = b->backoff_s * 2 > MAX_BACKOFF_S ? MAX_BACKOFF_S : b->backoff_s * 2;
}

/* One per peer, for the life of the server: (re)connects with backoff, sends the writes the peer
 * hasn't acknowledged, and notices when the connection dies. */
static void *peer_thread(void *arg) {
  Peer *p = arg;
  Backoff b = {.backoff_s = 1, .attempts = 0, .seed = (unsigned)time(NULL) ^ (unsigned)(p - peers) * 2654435761u};

  while (!atomic_load(&server_stopping)) {
    pthread_mutex_lock(&p->lock);
    bool connected = p->fd >= 0;
    pthread_mutex_unlock(&p->lock);

    if (!connected) {
      char why[160];
      int fd = dial(p, why, sizeof(why));
      if (fd < 0) {
        back_off(p, &b, why);
        continue;
      }
      pthread_mutex_lock(&p->lock);
      p->fd = fd;
      p->state = PEER_CATCHING_UP;
      pthread_mutex_unlock(&p->lock);
      log_message("Connected to peer %s\n", p->addr.addr);
    }

    /* Resend everything the peer hasn't acknowledged (writes made while it was down, or that a client
     * thread failed to deliver). Only once that's done do client threads replicate to it directly. */
    bool caught_up = sync_send_pending(p);

    pthread_mutex_lock(&p->lock);
    if (caught_up && p->state == PEER_CATCHING_UP) {
      p->state = PEER_UP;
      b.backoff_s = 1;
      b.attempts = 0;
      log_message("Peer %s is up\n", p->addr.addr);
    }
    if (p->fd >= 0) {
      /* A peer only ever replies to requests, so anything readable now means it closed the
       * connection (or broke the protocol). */
      char c;
      ssize_t n = recv(p->fd, &c, 1, MSG_PEEK | MSG_DONTWAIT);
      if (n == 0) mark_down(p, "connection closed");
      else if (n > 0 || line_reader_has_data(&p->reader)) mark_down(p, "unexpected data");
      else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) mark_down(p, strerror(errno));
    }
    connected = p->fd >= 0;
    pthread_mutex_unlock(&p->lock);

    if (connected) wait_ms(p, CHECK_INTERVAL_MS);
    else if (!caught_up) back_off(p, &b, "lost the connection while catching up");
  }

  pthread_mutex_lock(&p->lock);
  if (p->fd >= 0) close(p->fd);
  p->fd = -1;
  p->state = PEER_DOWN;
  pthread_mutex_unlock(&p->lock);
  return NULL;
}

bool peers_start(const Config *config) {
  cfg = config;
  num_peers = 0;
  for (int i = 0; i < config->num_nodes; i++) {
    if (i == config->self) continue;
    Peer *p = &peers[num_peers++];
    p->addr = config->nodes[i];
    pthread_mutex_init(&p->lock, NULL);
    pthread_cond_init(&p->wake, NULL);
    p->fd = -1;
    p->state = PEER_DOWN;
  }
  for (int i = 0; i < num_peers; i++) {
    if (pthread_create(&peers[i].thread, NULL, peer_thread, &peers[i]) != 0) {
      log_message("Failed to start the thread for peer %s\n", peers[i].addr.addr);
      return false;
    }
    started[i] = true;
  }
  return true;
}

void peers_stop(void) {
  atomic_store(&server_stopping, true);
  for (int i = 0; i < num_peers; i++) {
    if (!started[i]) continue;
    pthread_mutex_lock(&peers[i].lock);
    pthread_cond_broadcast(&peers[i].wake);
    pthread_mutex_unlock(&peers[i].lock);
    pthread_join(peers[i].thread, NULL);
    started[i] = false;
  }
}
