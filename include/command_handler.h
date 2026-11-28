#ifndef COMMAND_HANDLER_H
#define COMMAND_HANDLER_H

#include "database.h"
#include <arpa/inet.h>
#include <stdbool.h>

#define MAX_REPLY_LEN (MAX_VALUE_LEN + 64)

/* Per-connection state. */
typedef struct {
  char client_ip[INET_ADDRSTRLEN];
  bool is_peer; /* passed the PEER handshake: may send SYNC_* */
} Session;

typedef struct {
  char text[MAX_REPLY_LEN]; /* always ends in \r\n */
  bool close;               /* close the connection after sending it */
} Reply;

/* Runs one request line (without its \r\n). The line is modified. */
void handle_command(Session *session, char *line, Reply *reply);

#endif // COMMAND_HANDLER_H
