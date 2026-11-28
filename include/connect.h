#ifndef CONNECT_H
#define CONNECT_H

#include "config.h"
#include "net.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>

typedef enum {
  PEER_DOWN,      /* not connected; the peer's thread keeps redialling */
  PEER_CATCHING_UP, /* connected, sending the writes it missed */
  PEER_UP         /* client threads replicate to it directly */
} PeerState;

typedef struct {
  NodeAddr addr;
  pthread_mutex_t lock; /* guards fd, state and reader; held for a whole request and its reply */
  pthread_cond_t wake;  /* wakes the peer's thread (connection lost, shutdown) */
  int fd;
  PeerState state;
  LineReader reader;
  pthread_t thread;
} Peer;

/* Set once shutdown starts; every loop checks it. */
extern atomic_bool server_stopping;

/* Starts one connection thread per peer (every node in the config except this one). */
bool peers_start(const Config *config);
/* Wakes and joins the peer threads, and closes their sockets. */
void peers_stop(void);

int peer_count(void);
Peer *peer_at(int i);

/* Sends one request line and reads its one-line reply; true if the reply is "OK". With require_up,
 * does nothing unless the peer is PEER_UP. Any failure closes the connection and marks the peer down;
 * its thread reconnects and resends from the pending table. */
bool peer_request(Peer *p, const char *line, bool require_up);

/* May this connection act as a peer? With cluster_key set, the key must match; otherwise the client's
 * IP must be one of the nodes. */
bool peer_auth_ok(const char *ip, const char *key);
bool is_node_ip(const char *ip);

#endif
