#ifndef CONFIG_H
#define CONFIG_H

#include <stdbool.h>

#define MAX_NODES 10
#define MAX_IP_LEN 16       /* "255.255.255.255" + NUL */
#define MAX_ADDR_LEN 22     /* "255.255.255.255:65535" + NUL */
#define MAX_PATH_LEN 512
#define MAX_SECRET_LEN 128

typedef struct {
  char ip[MAX_IP_LEN];
  int port;
  char addr[MAX_ADDR_LEN]; /* "ip:port": the node's name in logs and in the pending table */
} NodeAddr;

typedef struct {
  int port;            /* port for node entries without one, and the listen port when self has none */
  int listen_port;     /* the port this node listens on */
  int max_connections; /* client connections; peers get MAX_NODES extra slots */
  int num_nodes;
  NodeAddr nodes[MAX_NODES];
  int self;            /* index of this machine in nodes, or -1 if it isn't listed */
  char db_path[MAX_PATH_LEN];
  char cluster_key[MAX_SECRET_LEN]; /* shared secret peers must present; empty = check source IP only */
} Config;

/* Reads and validates the config file. On any error, prints why and returns false. */
bool read_config(const char *path, Config *config);

#endif
