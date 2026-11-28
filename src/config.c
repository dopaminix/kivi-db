#include "config.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *trim(char *s) {
  while (isspace((unsigned char)*s)) s++;
  char *end = s + strlen(s);
  while (end > s && isspace((unsigned char)end[-1])) *--end = '\0';
  return s;
}

static bool parse_int(const char *s, long min, long max, int *out) {
  char *end;
  errno = 0;
  long v = strtol(s, &end, 10);
  if (errno != 0 || end == s || *end != '\0' || v < min || v > max) return false;
  *out = (int)v;
  return true;
}

/* "1.2.3.4" or "1.2.3.4:8011" */
static bool parse_node(const char *text, int default_port, NodeAddr *node) {
  char buf[64];
  if (strlen(text) >= sizeof(buf)) return false;
  strcpy(buf, text);

  int port = default_port;
  char *colon = strchr(buf, ':');
  if (colon) {
    *colon = '\0';
    if (!parse_int(colon + 1, 1, 65535, &port)) return false;
  }

  struct in_addr tmp;
  if (inet_pton(AF_INET, buf, &tmp) != 1) return false;

  memset(node, 0, sizeof(*node));
  snprintf(node->ip, sizeof(node->ip), "%s", buf);
  node->port = port;
  snprintf(node->addr, sizeof(node->addr), "%s:%d", node->ip, port);
  return true;
}

/* Which entry of nodes= is this machine? self= decides if given; otherwise look for an entry whose IP
 * belongs to one of our network interfaces. Returns the index, -1 if none, -2 on error. */
static int find_self(const Config *c, const char *self_spec) {
  if (self_spec[0]) {
    NodeAddr want;
    if (!parse_node(self_spec, c->port, &want)) {
      fprintf(stderr, "config: self=%s is not an IPv4 address (optionally with :port)\n", self_spec);
      return -2;
    }
    bool match_port = strchr(self_spec, ':') != NULL;
    int found = -1, matches = 0;
    for (int i = 0; i < c->num_nodes; i++) {
      if (strcmp(c->nodes[i].ip, want.ip) == 0 && (!match_port || c->nodes[i].port == want.port)) {
        found = i;
        matches++;
      }
    }
    if (matches == 1) return found;
    if (matches == 0) fprintf(stderr, "config: self=%s is not one of the nodes\n", self_spec);
    else fprintf(stderr, "config: self=%s matches several nodes; add the port\n", self_spec);
    return -2;
  }

  struct ifaddrs *ifs;
  if (getifaddrs(&ifs) != 0) {
    perror("getifaddrs");
    return -1;
  }
  int found = -1, matches = 0;
  for (int i = 0; i < c->num_nodes; i++) {
    for (struct ifaddrs *it = ifs; it; it = it->ifa_next) {
      if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET) continue;
      char ip[INET_ADDRSTRLEN];
      inet_ntop(AF_INET, &((struct sockaddr_in *)it->ifa_addr)->sin_addr, ip, sizeof(ip));
      if (strcmp(ip, c->nodes[i].ip) == 0) {
        found = i;
        matches++;
        break;
      }
    }
  }
  freeifaddrs(ifs);
  if (matches > 1) {
    fprintf(stderr, "config: several nodes are addresses of this machine; set self=ip:port\n");
    return -2;
  }
  return found;
}

bool read_config(const char *path, Config *config) {
  memset(config, 0, sizeof(*config));
  config->port = 8010;
  config->max_connections = 100;
  config->self = -1;
  snprintf(config->db_path, sizeof(config->db_path), "kivi.db");

  FILE *file = fopen(path, "r");
  if (!file) {
    fprintf(stderr, "config: cannot open %s: %s\n", path, strerror(errno));
    return false;
  }

  char nodes_spec[1024] = "";
  char self_spec[64] = "";
  char line[1024];
  int line_no = 0;
  bool ok = true;

  while (ok && fgets(line, sizeof(line), file)) {
    line_no++;
    if (!strchr(line, '\n') && !feof(file)) {
      fprintf(stderr, "config: line %d is too long\n", line_no);
      ok = false;
      break;
    }
    char *s = trim(line);
    if (*s == '\0' || *s == '#') continue;

    char *eq = strchr(s, '=');
    if (!eq) {
      fprintf(stderr, "config: line %d: expected key=value\n", line_no);
      ok = false;
      break;
    }
    *eq = '\0';
    char *key = trim(s), *value = trim(eq + 1);

    if (strcmp(key, "port") == 0) {
      ok = parse_int(value, 1, 65535, &config->port);
    } else if (strcmp(key, "max_connections") == 0) {
      ok = parse_int(value, 1, 100000, &config->max_connections);
    } else if (strcmp(key, "nodes") == 0) {
      ok = strlen(value) < sizeof(nodes_spec);
      if (ok) strcpy(nodes_spec, value);
    } else if (strcmp(key, "self") == 0) {
      ok = strlen(value) < sizeof(self_spec);
      if (ok) strcpy(self_spec, value);
    } else if (strcmp(key, "db") == 0) {
      ok = *value && strlen(value) < sizeof(config->db_path);
      if (ok) strcpy(config->db_path, value);
    } else if (strcmp(key, "cluster_key") == 0) {
      ok = strlen(value) < sizeof(config->cluster_key) && !strpbrk(value, " \t");
      if (ok) strcpy(config->cluster_key, value);
    } else {
      fprintf(stderr, "config: line %d: unknown key '%s' (ignored)\n", line_no, key);
    }
    if (!ok) fprintf(stderr, "config: line %d: bad value for %s: '%s'\n", line_no, key, value);
  }
  fclose(file);
  if (!ok) return false;

  /* nodes are parsed after the whole file so that port= may come after nodes= */
  char *save = NULL;
  for (char *tok = strtok_r(nodes_spec, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
    char *entry = trim(tok);
    if (*entry == '\0') continue;
    if (config->num_nodes == MAX_NODES) {
      fprintf(stderr, "config: more than %d nodes\n", MAX_NODES);
      return false;
    }
    if (!parse_node(entry, config->port, &config->nodes[config->num_nodes])) {
      fprintf(stderr, "config: node '%s' is not an IPv4 address (optionally with :port)\n", entry);
      return false;
    }
    for (int i = 0; i < config->num_nodes; i++) {
      if (strcmp(config->nodes[i].addr, config->nodes[config->num_nodes].addr) == 0) {
        fprintf(stderr, "config: node %s is listed twice\n", entry);
        return false;
      }
    }
    config->num_nodes++;
  }

  config->self = find_self(config, self_spec);
  if (config->self == -2) return false;
  config->listen_port = config->self >= 0 ? config->nodes[config->self].port : config->port;
  return true;
}
