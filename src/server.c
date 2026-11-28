#include "command_handler.h"
#include "config.h"
#include "connect.h"
#include "database.h"
#include "log.h"
#include "net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define CONFIG_FILE "server.conf"
#define BACKLOG_QUEUE_SIZE 100
#define SHUTDOWN_WAIT_S 10
#define WELCOME "Welcome to kivi db\r\n"

atomic_bool server_stopping = false;
static int wake_pipe[2]; /* the signal thread writes here to wake main() */
static Config config;

/* Open client connections, so shutdown can wake their threads and wait for them. */
static pthread_mutex_t clients_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t clients_done = PTHREAD_COND_INITIALIZER;
static int *client_fds; /* -1 = free slot */
static int client_slots;
static int num_clients;

typedef struct {
  int fd;
  int slot;
  char ip[INET_ADDRSTRLEN];
} Client;

/* Takes a slot for fd. Peers may use MAX_NODES slots beyond max_connections, so a flood of clients
 * can't stop replication. Returns the slot, or -1 if full. */
static int add_client(int fd, const char *ip) {
  int limit = config.max_connections + (is_node_ip(ip) ? MAX_NODES : 0);
  int slot = -1;
  pthread_mutex_lock(&clients_lock);
  if (num_clients < limit) {
    for (int i = 0; i < client_slots; i++) {
      if (client_fds[i] < 0) {
        client_fds[i] = fd;
        num_clients++;
        slot = i;
        break;
      }
    }
  }
  pthread_mutex_unlock(&clients_lock);
  return slot;
}

/* Called before close(fd), so shutdown never touches an fd number that has been reused. */
static void remove_client(int slot) {
  pthread_mutex_lock(&clients_lock);
  client_fds[slot] = -1;
  num_clients--;
  pthread_cond_broadcast(&clients_done);
  pthread_mutex_unlock(&clients_lock);
}

// worker thread to handle one connected client (or peer)
static void *worker(void *args) {
  Client *client = args;
  Session session = {.is_peer = false};
  snprintf(session.client_ip, sizeof(session.client_ip), "%s", client->ip);

  LineReader reader;
  char line[MAX_LINE_LEN + 1];
  Reply reply;
  line_reader_init(&reader, client->fd);

  if (send_str(client->fd, WELCOME)) {
    for (;;) {
      int rc = read_line(&reader, line, sizeof(line));
      if (rc == LINE_EOF || rc == LINE_ERROR) break;
      if (rc == LINE_TOO_LONG) {
        if (!send_str(client->fd, "Error: Line too long.\r\n")) break;
        continue;
      }
      if (line[strspn(line, " \t")] == '\0') continue; /* blank line (e.g. Enter in telnet) */

      handle_command(&session, line, &reply);
      if (!send_str(client->fd, reply.text) || reply.close) break;
    }
  }

  log_message("%s %s disconnected\n", session.is_peer ? "Peer" : "Client", client->ip);
  remove_client(client->slot);
  close(client->fd);
  free(client);
  return NULL;
}

/* SIGINT/SIGTERM are blocked in every thread and taken here with sigwait(), so no signal handler
 * runs at all (a handler may only call async-signal-safe functions, and the old one called printf,
 * sqlite3_close and exit). The first signal asks main() to shut down; a second one forces an exit. */
static void *signal_thread(void *arg) {
  const sigset_t *set = arg;
  int sig, count = 0;
  while (sigwait(set, &sig) == 0) {
    if (++count > 1) {
      log_message("Second signal: exiting immediately\n");
      _exit(1);
    }
    log_message("Received %s\n", sig == SIGINT ? "SIGINT" : "SIGTERM");
    if (write(wake_pipe[1], "x", 1) != 1) _exit(1); /* can't happen: the pipe is empty */
  }
  return NULL;
}

static void reject(int fd, const char *msg) {
  (void)send(fd, msg, strlen(msg), MSG_DONTWAIT | MSG_NOSIGNAL);
  close(fd);
}

static void accept_one(int server_fd, const pthread_attr_t *attr) {
  struct sockaddr_in address;
  socklen_t addrlen = sizeof(address);
  int fd = accept(server_fd, (struct sockaddr *)&address, &addrlen);
  if (fd >= 0) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK); /* BSDs inherit it from server_fd */
  if (fd < 0) {
    if (errno == EINTR || errno == ECONNABORTED || errno == EAGAIN || errno == EWOULDBLOCK) return;
    log_message("accept failed: %s\n", strerror(errno));
    if (errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM) {
      struct timespec pause = {.tv_sec = 0, .tv_nsec = 100 * 1000000L}; /* let connections close */
      nanosleep(&pause, NULL);
    }
    return;
  }

  char ip[INET_ADDRSTRLEN];
  inet_ntop(AF_INET, &address.sin_addr, ip, sizeof(ip));
  int slot = add_client(fd, ip);
  if (slot < 0) {
    log_message("Refused %s: too many connections\n", ip);
    reject(fd, "Error: Too many connections.\r\n");
    return;
  }
  set_nodelay(fd);

  Client *client = malloc(sizeof(Client));
  pthread_t thread;
  if (client) {
    client->fd = fd;
    client->slot = slot;
    snprintf(client->ip, sizeof(client->ip), "%s", ip);
    if (pthread_create(&thread, attr, worker, client) == 0) {
      log_message("New connection from %s\n", ip);
      return;
    }
    free(client);
  }
  log_message("Could not start a thread for %s\n", ip);
  remove_client(slot);
  reject(fd, "Error: Internal error.\r\n");
}

/* Wakes every connection thread and waits for them to finish. */
static bool close_clients(void) {
  struct timespec deadline;
  clock_gettime(CLOCK_REALTIME, &deadline);
  deadline.tv_sec += SHUTDOWN_WAIT_S;

  pthread_mutex_lock(&clients_lock);
  for (int i = 0; i < client_slots; i++) {
    if (client_fds[i] >= 0) shutdown(client_fds[i], SHUT_RDWR); /* their read_line returns EOF */
  }
  while (num_clients > 0) {
    if (pthread_cond_timedwait(&clients_done, &clients_lock, &deadline) == ETIMEDOUT) break;
  }
  int left = num_clients;
  pthread_mutex_unlock(&clients_lock);
  if (left > 0) log_message("%d connections did not finish in %d s\n", left, SHUTDOWN_WAIT_S);
  return left == 0;
}

int main(int argc, char const *argv[]) {
  setvbuf(stdout, NULL, _IOLBF, 0); /* one write per log line, even when stdout is a file */
  tzset();

  if (argc > 2) {
    fprintf(stderr, "usage: %s [config file]   (default: %s)\n", argv[0], CONFIG_FILE);
    return 1;
  }
  if (!read_config(argc == 2 ? argv[1] : CONFIG_FILE, &config)) return 1;

  /* SIGPIPE would kill the process when a peer or client disconnects mid-send; errors come back
   * from send() instead. SIGINT/SIGTERM are blocked before any thread starts (threads inherit the
   * mask) and handled by signal_thread. */
  signal(SIGPIPE, SIG_IGN);
  static sigset_t stop_signals;
  sigemptyset(&stop_signals);
  sigaddset(&stop_signals, SIGINT);
  sigaddset(&stop_signals, SIGTERM);
  pthread_sigmask(SIG_BLOCK, &stop_signals, NULL);
  pthread_t sig_thread;
  if (pipe(wake_pipe) != 0 || pthread_create(&sig_thread, NULL, signal_thread, &stop_signals) != 0) {
    perror("signal setup failed");
    return 1;
  }
  pthread_detach(sig_thread);

  if (initialize_database(&config) != 0) {
    fprintf(stderr, "Failed to initialize database.\n");
    return 1;
  }

  client_slots = config.max_connections + MAX_NODES;
  client_fds = malloc(sizeof(int) * (size_t)client_slots);
  if (!client_fds) {
    fprintf(stderr, "Out of memory\n");
    return 1;
  }
  for (int i = 0; i < client_slots; i++) client_fds[i] = -1;

  int server_fd = socket(AF_INET, SOCK_STREAM, 0);
  if (server_fd < 0) {
    perror("socket failed");
    return 1;
  }
  int opt = 1;
  if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
    perror("setsockopt(SO_REUSEADDR) failed");
    return 1;
  }
  struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = htons(config.listen_port)};
  address.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(server_fd, (struct sockaddr *)&address, sizeof(address)) < 0) {
    perror("bind failed");
    return 1;
  }
  /* non-blocking, so accept() can't hang if a connection is reset between poll() and accept() */
  fcntl(server_fd, F_SETFL, fcntl(server_fd, F_GETFL) | O_NONBLOCK);
  if (listen(server_fd, BACKLOG_QUEUE_SIZE) < 0) {
    perror("listen failed");
    return 1;
  }

  if (config.self >= 0) {
    log_message("Node %s listening on port %d\n", config.nodes[config.self].addr, config.listen_port);
  } else {
    log_message("Listening on port %d\n", config.listen_port);
    if (config.num_nodes > 0) {
      log_message("This machine is not in nodes=; it will replicate to all %d nodes\n", config.num_nodes);
    }
  }

  if (!peers_start(&config)) {
    peers_stop();
    close_database();
    return 1;
  }

  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);

  struct pollfd fds[2] = {{.fd = server_fd, .events = POLLIN}, {.fd = wake_pipe[0], .events = POLLIN}};
  for (;;) {
    if (poll(fds, 2, -1) < 0) {
      if (errno != EINTR) log_message("poll failed: %s\n", strerror(errno));
      continue;
    }
    if (fds[1].revents) break; /* shutdown requested */
    if (fds[0].revents & POLLIN) accept_one(server_fd, &attr);
  }

  log_message("Shutting down the server gracefully...\n");
  close(server_fd);
  atomic_store(&server_stopping, true);
  bool clients_closed = close_clients();
  peers_stop();
  pthread_attr_destroy(&attr);
  if (clients_closed) {
    close_database();
    free(client_fds);
  } /* else a thread may still be using them; SQLite's journal keeps the file consistent anyway */
  log_message("Server stopped.\n");
  return 0;
}
