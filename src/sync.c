#include "sync.h"
#include "database.h"
#include "log.h"

#include <stdio.h>

#define PENDING_BATCH 64

/* "SYNC_SET " + key + " " + version (at most 19 digits) + " " + value must fit in one line. */
_Static_assert(9 + MAX_KEY_LEN + 1 + 19 + 1 + MAX_VALUE_LEN <= MAX_LINE_LEN, "sync line can be too long");

static bool format_sync(char *line, size_t cap, const char *key, int64_t ver, bool deleted,
                        const char *value) {
  int n = deleted ? snprintf(line, cap, "SYNC_DELETE %s %lld\r\n", key, (long long)ver)
                  : snprintf(line, cap, "SYNC_SET %s %lld %s\r\n", key, (long long)ver, value);
  return n > 0 && (size_t)n < cap; /* never truncate: a cut value would replicate the wrong data */
}

void sync_replicate(const char *key, int64_t ver, bool deleted, const char *value) {
  char line[MAX_LINE_LEN + 3];
  if (!format_sync(line, sizeof(line), key, ver, deleted, value)) {
    log_message("Write to %s is too long to replicate\n", key);
    return;
  }
  for (int i = 0; i < peer_count(); i++) {
    if (atomic_load(&server_stopping)) return; /* still pending; sent after restart */
    Peer *p = peer_at(i);
    if (peer_request(p, line, true)) db_pending_done(p->addr.addr, key, ver);
  }
}

bool sync_send_pending(Peer *p) {
  char keys[PENDING_BATCH][MAX_KEY_LEN + 1];
  char line[MAX_LINE_LEN + 3];
  Record rec;

  for (;;) {
    int n = db_pending_keys(p->addr.addr, keys, PENDING_BATCH);
    if (n < 0) return false;
    if (n == 0) return true;

    for (int i = 0; i < n; i++) {
      if (atomic_load(&server_stopping)) return false;
      StoreResult r = db_get_record(keys[i], &rec);
      if (r == STORE_ERROR) return false;
      if (r == STORE_NOT_FOUND) { /* can't happen (rows are never removed), but don't retry forever */
        db_pending_done(p->addr.addr, keys[i], INT64_MAX);
        continue;
      }
      /* send the key's current state: it covers the pending write and anything after it */
      if (!format_sync(line, sizeof(line), keys[i], rec.ver, rec.deleted, rec.value)) {
        db_pending_done(p->addr.addr, keys[i], INT64_MAX);
        continue;
      }
      if (!peer_request(p, line, false)) return false;
      db_pending_done(p->addr.addr, keys[i], rec.ver);
    }
  }
}
