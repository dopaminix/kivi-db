#ifndef SYNC_H
#define SYNC_H

#include "connect.h"
#include <stdbool.h>
#include <stdint.h>

/* Peer protocol (only on connections that passed the PEER handshake):
 *   SYNC_SET <key> <version> <value>\r\n   ->  OK\r\n
 *   SYNC_DELETE <key> <version>\r\n        ->  OK\r\n
 * A replica applies a write only if its version is newer than the one it has, so writes can arrive
 * late, twice or out of order and every node still ends with the same value. */

/* Sends a committed client write to every peer that is up, waiting for each reply. Peers that are
 * down, or fail, get it later from the pending table. */
void sync_replicate(const char *key, int64_t ver, bool deleted, const char *value);

/* Sends every write still pending for p. False if the connection failed on the way. */
bool sync_send_pending(Peer *p);

#endif // SYNC_H
