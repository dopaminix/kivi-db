#include "net.h"

#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>

void line_reader_init(LineReader *r, int fd) {
  r->fd = fd;
  r->start = r->end = 0;
  r->discarding = false;
}

bool line_reader_has_data(const LineReader *r) { return r->end > r->start; }

int read_line(LineReader *r, char *line, size_t cap) {
  for (;;) {
    char *begin = r->buf + r->start;
    char *nl = memchr(begin, '\n', r->end - r->start);
    if (nl) {
      size_t len = (size_t)(nl - begin);
      bool too_long = r->discarding;
      r->discarding = false;
      if (!too_long) {
        size_t n = (len > 0 && begin[len - 1] == '\r') ? len - 1 : len;
        if (n >= cap) {
          too_long = true;
        } else {
          memcpy(line, begin, n);
          line[n] = '\0';
        }
      }
      r->start += len + 1;
      return too_long ? LINE_TOO_LONG : LINE_OK;
    }

    /* no complete line buffered: make room and read more */
    if (r->start > 0) {
      memmove(r->buf, r->buf + r->start, r->end - r->start);
      r->end -= r->start;
      r->start = 0;
    }
    if (r->end == sizeof(r->buf)) { /* a line longer than the buffer: skip it up to its \n */
      r->discarding = true;
      r->end = 0;
    }

    ssize_t n = recv(r->fd, r->buf + r->end, sizeof(r->buf) - r->end, 0);
    if (n == 0) return LINE_EOF;
    if (n < 0) {
      if (errno == EINTR) continue;
      return LINE_ERROR;
    }
    r->end += (size_t)n;
  }
}

bool send_all(int fd, const char *buf, size_t len) {
  while (len > 0) {
    ssize_t n = send(fd, buf, len, MSG_NOSIGNAL);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    buf += n;
    len -= (size_t)n;
  }
  return true;
}

bool send_str(int fd, const char *s) { return send_all(fd, s, strlen(s)); }

void set_io_timeout(int fd, int seconds) {
  struct timeval tv = {.tv_sec = seconds, .tv_usec = 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

void set_nodelay(int fd) {
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}
