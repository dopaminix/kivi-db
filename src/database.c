// src/database.c
#include "database.h"
#include "log.h"

#include <pthread.h>
#include <sqlite3.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static sqlite3 *db = NULL;

/* All threads share one connection. The lock makes each operation, and each transaction, run on its
 * own; SQLite would serialize calls on one connection anyway, but a transaction (BEGIN ... COMMIT)
 * belongs to the connection, so two threads must never interleave inside one. */
static pthread_mutex_t db_lock = PTHREAD_MUTEX_INITIALIZER;

static int node_id;
static int64_t clock_ms; /* hybrid logical clock; guarded by db_lock */
static char peers[MAX_NODES][MAX_ADDR_LEN];
static int num_peers;

enum { Q_BEGIN, Q_COMMIT, Q_ROLLBACK, Q_GET, Q_PUT, Q_PENDING_ADD, Q_PENDING_DONE, Q_PENDING_LIST, Q_COUNT };

static const char *const sql[Q_COUNT] = {
    [Q_BEGIN] = "BEGIN IMMEDIATE",
    [Q_COMMIT] = "COMMIT",
    [Q_ROLLBACK] = "ROLLBACK",
    [Q_GET] = "SELECT value, ver, deleted FROM key_value_store WHERE key = ?1",
    /* last writer wins: a row is only replaced by a higher version */
    [Q_PUT] = "INSERT INTO key_value_store (key, value, ver, deleted) VALUES (?1, ?2, ?3, ?4) "
              "ON CONFLICT (key) DO UPDATE SET value = excluded.value, ver = excluded.ver, "
              "deleted = excluded.deleted WHERE excluded.ver > key_value_store.ver",
    [Q_PENDING_ADD] = "INSERT INTO pending (peer, key, ver) VALUES (?1, ?2, ?3) "
                      "ON CONFLICT (peer, key) DO UPDATE SET ver = excluded.ver "
                      "WHERE excluded.ver > pending.ver",
    [Q_PENDING_DONE] = "DELETE FROM pending WHERE peer = ?1 AND key = ?2 AND ver <= ?3",
    [Q_PENDING_LIST] = "SELECT key FROM pending WHERE peer = ?1 LIMIT ?2",
};

/* Prepared once and reused. Text is bound with SQLITE_STATIC, so every use ends with finish(),
 * which also clears the bindings before the caller's buffers go away. */
static sqlite3_stmt *stmt[Q_COUNT];

static void finish(sqlite3_stmt *s) {
  sqlite3_reset(s);
  sqlite3_clear_bindings(s);
}

static bool run(int q) {
  int rc = sqlite3_step(stmt[q]);
  finish(stmt[q]);
  return rc == SQLITE_DONE;
}

static void db_error(const char *what) { log_message("database error (%s): %s\n", what, sqlite3_errmsg(db)); }

static int64_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* A version higher than every version this node has written or seen, and higher than `above`. */
static int64_t next_version(int64_t above) {
  int64_t t = now_ms();
  if (t <= clock_ms) t = clock_ms + 1;
  if (t <= (above >> 8)) t = (above >> 8) + 1;
  clock_ms = t;
  return (t << 8) | node_id;
}

bool db_version_plausible(int64_t ver) {
  const int64_t one_year_ms = 366LL * 24 * 3600 * 1000;
  return ver > 0 && (ver >> 8) <= now_ms() + one_year_ms; /* reject garbage before it moves our clock */
}

/* Reads key's row. Returns 1 if there is one (possibly a tombstone), 0 if not, -1 on error.
 * value may be NULL. Caller holds db_lock. */
static int lookup(const char *key, int64_t *ver, bool *deleted, char *value, size_t cap) {
  sqlite3_stmt *s = stmt[Q_GET];
  sqlite3_bind_text(s, 1, key, -1, SQLITE_STATIC);
  int rc = sqlite3_step(s);
  int found = -1;
  if (rc == SQLITE_ROW) {
    *ver = sqlite3_column_int64(s, 1);
    *deleted = sqlite3_column_int(s, 2) != 0;
    if (value && cap > 0) {
      const unsigned char *text = sqlite3_column_text(s, 0);
      size_t n = text ? (size_t)sqlite3_column_bytes(s, 0) : 0;
      if (n >= cap) n = cap - 1;
      if (n) memcpy(value, text, n);
      value[n] = '\0';
    }
    found = 1;
  } else if (rc == SQLITE_DONE) {
    found = 0;
  } else {
    db_error("read");
  }
  finish(s);
  return found;
}

static bool put(const char *key, const char *value, int64_t ver, bool deleted) {
  sqlite3_stmt *s = stmt[Q_PUT];
  sqlite3_bind_text(s, 1, key, -1, SQLITE_STATIC);
  if (deleted) sqlite3_bind_null(s, 2);
  else sqlite3_bind_text(s, 2, value, -1, SQLITE_STATIC);
  sqlite3_bind_int64(s, 3, ver);
  sqlite3_bind_int(s, 4, deleted ? 1 : 0);
  return run(Q_PUT);
}

typedef enum { MUST_BE_NEW, MUST_EXIST } Precondition;

static StoreResult local_write(const char *key, const char *value, bool deleted, Precondition pre,
                               int64_t *ver_out) {
  StoreResult result = STORE_ERROR;
  int64_t cur_ver = 0, ver;
  bool cur_deleted = false, exists;
  int found;

  pthread_mutex_lock(&db_lock);
  if (!run(Q_BEGIN)) {
    db_error("begin");
    goto out;
  }

  found = lookup(key, &cur_ver, &cur_deleted, NULL, 0);
  if (found < 0) goto rollback;
  exists = found == 1 && !cur_deleted;
  if (pre == MUST_BE_NEW && exists) {
    result = STORE_EXISTS;
    goto rollback;
  }
  if (pre == MUST_EXIST && !exists) {
    result = STORE_NOT_FOUND;
    goto rollback;
  }

  ver = next_version(found == 1 ? cur_ver : 0);
  if (!put(key, value, ver, deleted)) {
    db_error("write");
    goto rollback;
  }
  for (int i = 0; i < num_peers; i++) {
    sqlite3_stmt *s = stmt[Q_PENDING_ADD];
    sqlite3_bind_text(s, 1, peers[i], -1, SQLITE_STATIC);
    sqlite3_bind_text(s, 2, key, -1, SQLITE_STATIC);
    sqlite3_bind_int64(s, 3, ver);
    if (!run(Q_PENDING_ADD)) {
      db_error("pending");
      goto rollback;
    }
  }
  if (!run(Q_COMMIT)) {
    db_error("commit");
    goto rollback;
  }
  *ver_out = ver;
  result = STORE_OK;
  goto out;

rollback:
  run(Q_ROLLBACK);
out:
  pthread_mutex_unlock(&db_lock);
  return result;
}

StoreResult db_set(const char *key, const char *value, int64_t *ver) {
  return local_write(key, value, false, MUST_BE_NEW, ver);
}

StoreResult db_update(const char *key, const char *value, int64_t *ver) {
  return local_write(key, value, false, MUST_EXIST, ver);
}

StoreResult db_delete(const char *key, int64_t *ver) { return local_write(key, NULL, true, MUST_EXIST, ver); }

StoreResult db_get(const char *key, char *value, size_t cap) {
  int64_t ver;
  bool deleted;
  pthread_mutex_lock(&db_lock);
  int found = lookup(key, &ver, &deleted, value, cap);
  pthread_mutex_unlock(&db_lock);
  if (found < 0) return STORE_ERROR;
  return (found == 1 && !deleted) ? STORE_OK : STORE_NOT_FOUND;
}

StoreResult db_get_record(const char *key, Record *rec) {
  pthread_mutex_lock(&db_lock);
  int found = lookup(key, &rec->ver, &rec->deleted, rec->value, sizeof(rec->value));
  pthread_mutex_unlock(&db_lock);
  if (found < 0) return STORE_ERROR;
  return found == 1 ? STORE_OK : STORE_NOT_FOUND;
}

StoreResult db_apply(const char *key, int64_t ver, bool deleted, const char *value) {
  pthread_mutex_lock(&db_lock);
  if ((ver >> 8) > clock_ms) clock_ms = ver >> 8; /* our next write must order after this one */
  bool ok = put(key, value, ver, deleted);
  if (!ok) db_error("apply");
  pthread_mutex_unlock(&db_lock);
  return ok ? STORE_OK : STORE_ERROR;
}

int db_pending_keys(const char *peer, char keys[][MAX_KEY_LEN + 1], int max) {
  pthread_mutex_lock(&db_lock);
  sqlite3_stmt *s = stmt[Q_PENDING_LIST];
  sqlite3_bind_text(s, 1, peer, -1, SQLITE_STATIC);
  sqlite3_bind_int(s, 2, max);
  int n = 0, rc = SQLITE_DONE;
  while (n < max && (rc = sqlite3_step(s)) == SQLITE_ROW) {
    const unsigned char *k = sqlite3_column_text(s, 0);
    size_t len = k ? (size_t)sqlite3_column_bytes(s, 0) : 0;
    if (!k || len > MAX_KEY_LEN) continue;
    memcpy(keys[n], k, len);
    keys[n][len] = '\0';
    n++;
  }
  if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
    db_error("pending list");
    n = -1;
  }
  finish(s);
  pthread_mutex_unlock(&db_lock);
  return n;
}

void db_pending_done(const char *peer, const char *key, int64_t ver) {
  pthread_mutex_lock(&db_lock);
  sqlite3_stmt *s = stmt[Q_PENDING_DONE];
  sqlite3_bind_text(s, 1, peer, -1, SQLITE_STATIC);
  sqlite3_bind_text(s, 2, key, -1, SQLITE_STATIC);
  sqlite3_bind_int64(s, 3, ver);
  if (!run(Q_PENDING_DONE)) db_error("pending done");
  pthread_mutex_unlock(&db_lock);
}

static bool exec(const char *what, const char *query) {
  char *errmsg = NULL;
  if (sqlite3_exec(db, query, NULL, NULL, &errmsg) != SQLITE_OK) {
    fprintf(stderr, "Database error (%s): %s\n", what, errmsg ? errmsg : sqlite3_errmsg(db));
    sqlite3_free(errmsg);
    return false;
  }
  return true;
}

/* Pending rows for nodes that were removed from the config would never be sent. */
static bool forget_removed_peers(void) {
  char query[64 + MAX_NODES * 2] = "DELETE FROM pending WHERE peer NOT IN (";
  for (int i = 0; i < num_peers; i++) strcat(query, i ? ",?" : "?");
  strcat(query, ")");

  sqlite3_stmt *s;
  if (sqlite3_prepare_v2(db, query, -1, &s, NULL) != SQLITE_OK) return false;
  for (int i = 0; i < num_peers; i++) sqlite3_bind_text(s, i + 1, peers[i], -1, SQLITE_STATIC);
  int rc = sqlite3_step(s);
  int dropped = sqlite3_changes(db); /* single-threaded at startup */
  sqlite3_finalize(s);
  if (dropped > 0) log_message("Dropped %d pending writes for nodes no longer in the config\n", dropped);
  return rc == SQLITE_DONE;
}

int initialize_database(const Config *config) {
  node_id = config->self >= 0 ? config->self : 255;
  num_peers = 0;
  for (int i = 0; i < config->num_nodes; i++) {
    if (i != config->self) strcpy(peers[num_peers++], config->nodes[i].addr);
  }

  if (sqlite3_open(config->db_path, &db) != SQLITE_OK) {
    fprintf(stderr, "Error opening db %s: %s\n", config->db_path, db ? sqlite3_errmsg(db) : "out of memory");
    close_database();
    return -1;
  }

  /* WAL: one fsync per commit instead of journal + database, and readers don't block the writer. */
  if (!exec("schema", "PRAGMA journal_mode = WAL;"
                      "CREATE TABLE IF NOT EXISTS key_value_store ("
                      "  key TEXT PRIMARY KEY, value TEXT,"
                      "  ver INTEGER NOT NULL DEFAULT 0, deleted INTEGER NOT NULL DEFAULT 0);"
                      "CREATE TABLE IF NOT EXISTS pending ("
                      "  peer TEXT NOT NULL, key TEXT NOT NULL, ver INTEGER NOT NULL,"
                      "  PRIMARY KEY (peer, key)) WITHOUT ROWID;")) {
    close_database();
    return -1;
  }

  /* kivi.db files from before versions existed have only (key, value): add the columns. */
  sqlite3_stmt *probe;
  if (sqlite3_prepare_v2(db, "SELECT ver, deleted FROM key_value_store", -1, &probe, NULL) == SQLITE_OK) {
    sqlite3_finalize(probe);
  } else if (exec("upgrade", "ALTER TABLE key_value_store ADD COLUMN ver INTEGER NOT NULL DEFAULT 0;"
                             "ALTER TABLE key_value_store ADD COLUMN deleted INTEGER NOT NULL DEFAULT 0;")) {
    log_message("Upgraded %s to the versioned schema\n", config->db_path);
  } else {
    close_database();
    return -1;
  }

  if (!forget_removed_peers()) {
    fprintf(stderr, "Database error (pending cleanup): %s\n", sqlite3_errmsg(db));
    close_database();
    return -1;
  }

  /* Start the clock after every version already stored, in case the wall clock went backwards. */
  sqlite3_stmt *s;
  if (sqlite3_prepare_v2(db, "SELECT max(ver) FROM key_value_store", -1, &s, NULL) == SQLITE_OK) {
    if (sqlite3_step(s) == SQLITE_ROW) clock_ms = sqlite3_column_int64(s, 0) >> 8;
    sqlite3_finalize(s);
  }

  for (int q = 0; q < Q_COUNT; q++) {
    if (sqlite3_prepare_v2(db, sql[q], -1, &stmt[q], NULL) != SQLITE_OK) {
      fprintf(stderr, "Error preparing statement: %s\n", sqlite3_errmsg(db));
      close_database();
      return -1;
    }
  }
  return 0;
}

void close_database(void) {
  for (int q = 0; q < Q_COUNT; q++) {
    sqlite3_finalize(stmt[q]); /* no-op on NULL */
    stmt[q] = NULL;
  }
  if (db != NULL) {
    sqlite3_close(db);
    db = NULL;
  }
}
