// include/database.h
#ifndef DATABASE_H
#define DATABASE_H

#include "config.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MAX_KEY_LEN 256
#define MAX_VALUE_LEN 4096

typedef enum { STORE_OK, STORE_EXISTS, STORE_NOT_FOUND, STORE_ERROR } StoreResult;

/* A key's current state, including deletions (tombstones), as replicated to peers. */
typedef struct {
  int64_t ver;
  bool deleted;
  char value[MAX_VALUE_LEN + 1];
} Record;

/* Every write gets a version: (hybrid logical clock in ms << 8) | node id. Versions only grow, a
 * write made after this node saw another write always gets a higher version, and the node id
 * breaks ties, so every node orders any two writes the same way (last writer wins). */

int initialize_database(const Config *config);
void close_database(void);

/* Client writes. Each one checks the key, writes it with a new version and records it as pending
 * for every peer, in one transaction. *ver gets the version written. */
StoreResult db_set(const char *key, const char *value, int64_t *ver);    /* fails if the key exists */
StoreResult db_update(const char *key, const char *value, int64_t *ver); /* fails if it doesn't */
StoreResult db_delete(const char *key, int64_t *ver);                    /* leaves a tombstone */
StoreResult db_get(const char *key, char *value, size_t cap);

/* A write replicated from a peer: applied only if its version is newer than ours. */
StoreResult db_apply(const char *key, int64_t ver, bool deleted, const char *value);
bool db_version_plausible(int64_t ver);

/* Outbox of writes a peer hasn't acknowledged yet. */
StoreResult db_get_record(const char *key, Record *rec);
int db_pending_keys(const char *peer, char keys[][MAX_KEY_LEN + 1], int max); /* -1 on error */
void db_pending_done(const char *peer, const char *key, int64_t ver);

#endif // DATABASE_H
