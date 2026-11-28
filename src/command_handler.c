#include "command_handler.h"
#include "connect.h"
#include "log.h"
#include "sync.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static bool is_space(char c) { return c == ' ' || c == '\t'; }

/* Next space-separated word, or NULL. */
static char *next_word(char **p) {
  char *s = *p;
  while (is_space(*s)) s++;
  if (*s == '\0') {
    *p = s;
    return NULL;
  }
  char *start = s;
  while (*s && !is_space(*s)) s++;
  if (*s) *s++ = '\0';
  *p = s;
  return start;
}

/* The rest of the line without surrounding spaces (a value may contain spaces), or NULL if empty. */
static char *rest_of_line(char **p) {
  char *s = *p;
  while (is_space(*s)) s++;
  char *end = s + strlen(s);
  while (end > s && is_space(end[-1])) *--end = '\0';
  *p = end;
  return *s ? s : NULL;
}

static void reply(Reply *r, const char *text) { snprintf(r->text, sizeof(r->text), "%s\r\n", text); }

static bool parse_version(const char *s, int64_t *ver) {
  char *end;
  errno = 0;
  long long v = strtoll(s, &end, 10);
  if (errno != 0 || end == s || *end != '\0' || !db_version_plausible(v)) return false;
  *ver = v;
  return true;
}

static void client_write(Reply *r, StoreResult result, const char *key, int64_t ver, bool deleted,
                         const char *value, const char *ok_text) {
  switch (result) {
  case STORE_OK:
    /* committed here and queued for every peer; sent now to the ones that are up */
    sync_replicate(key, ver, deleted, value);
    reply(r, ok_text);
    break;
  case STORE_EXISTS:
    snprintf(r->text, sizeof(r->text), "Error: Key %s already exists.\r\n", key);
    break;
  case STORE_NOT_FOUND:
    reply(r, "Error: Key not found.");
    break;
  case STORE_ERROR:
    reply(r, "Error: Internal error.");
    break;
  }
}

void handle_command(Session *session, char *line, Reply *r) {
  r->close = false;
  char *p = line;
  char *command = next_word(&p);
  if (!command) {
    reply(r, "Error: Invalid command.");
    return;
  }

  bool takes_value = strcasecmp(command, "set") == 0 || strcasecmp(command, "update") == 0;
  bool takes_key = takes_value || strcasecmp(command, "get") == 0 || strcasecmp(command, "delete") == 0;

  if (takes_key) {
    char *key = next_word(&p);
    char *value = takes_value ? rest_of_line(&p) : next_word(&p);
    if (!key || (takes_value && !value) || (!takes_value && value)) {
      reply(r, "Error: Invalid command.");
      return;
    }
    if (strlen(key) > MAX_KEY_LEN) {
      reply(r, "Error: Key too long.");
      return;
    }
    if (value && strlen(value) > MAX_VALUE_LEN) {
      reply(r, "Error: Value too long.");
      return;
    }

    /* (the store call must run before client_write reads ver: argument order is unspecified in C) */
    int64_t ver = 0;
    StoreResult res;
    if (strcasecmp(command, "set") == 0) {
      res = db_set(key, value, &ver);
      client_write(r, res, key, ver, false, value, "DONE");
    } else if (strcasecmp(command, "update") == 0) {
      res = db_update(key, value, &ver);
      client_write(r, res, key, ver, false, value, "Updated successfully.");
    } else if (strcasecmp(command, "delete") == 0) {
      char ok_text[MAX_KEY_LEN + 16];
      snprintf(ok_text, sizeof(ok_text), "DELETED %s", key);
      res = db_delete(key, &ver);
      client_write(r, res, key, ver, true, NULL, ok_text);
    } else {
      char found[MAX_VALUE_LEN + 1];
      res = db_get(key, found, sizeof(found));
      if (res == STORE_OK) reply(r, found);
      else reply(r, res == STORE_NOT_FOUND ? "Error: Key not found." : "Error: Internal error.");
    }
    return;
  }

  if (strcasecmp(command, "exit") == 0 && !next_word(&p)) {
    reply(r, "Goodbye!");
    r->close = true;
    return;
  }

  /* ---- peer commands ---- */
  if (strcasecmp(command, "PEER") == 0) {
    char *key = next_word(&p);
    if (next_word(&p) || !peer_auth_ok(session->client_ip, key)) {
      log_message("Refused a peer handshake from %s\n", session->client_ip);
      reply(r, "Error: Permission denied.");
      r->close = true;
      return;
    }
    session->is_peer = true;
    reply(r, "OK");
    return;
  }

  bool sync_set = strcasecmp(command, "SYNC_SET") == 0;
  if (sync_set || strcasecmp(command, "SYNC_DELETE") == 0) {
    if (!session->is_peer) {
      reply(r, "Error: Permission denied.");
      return;
    }
    char *key = next_word(&p);
    char *ver_text = next_word(&p);
    char *value = sync_set ? rest_of_line(&p) : next_word(&p);
    int64_t ver;
    if (!key || !ver_text || (sync_set && !value) || (!sync_set && value) || strlen(key) > MAX_KEY_LEN ||
        (value && strlen(value) > MAX_VALUE_LEN) || !parse_version(ver_text, &ver)) {
      reply(r, "Error: Invalid command.");
      return;
    }
    reply(r, db_apply(key, ver, !sync_set, value) == STORE_OK ? "OK" : "Error: Internal error.");
    return;
  }

  reply(r, "Error: Invalid command.");
}
