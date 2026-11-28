#ifndef NET_H
#define NET_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/socket.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0 /* not on macOS; main() ignores SIGPIPE process-wide anyway */
#endif

/* Longest request or reply line, not counting the \r\n. */
#define MAX_LINE_LEN 8192

/* Splits a TCP byte stream into lines. A read() can return part of a line or several lines,
 * so bytes are buffered until a \n arrives. */
typedef struct {
  int fd;
  size_t start, end;   /* unread bytes are buf[start..end) */
  bool discarding;     /* inside a line that was too long; drop bytes up to its \n */
  char buf[MAX_LINE_LEN + 2];
} LineReader;

enum { LINE_OK = 1, LINE_EOF = 0, LINE_ERROR = -1, LINE_TOO_LONG = -2 };

void line_reader_init(LineReader *r, int fd);

/* Reads the next line ending in \n into line (a \r before the \n is dropped) and NUL-terminates it.
 * Returns LINE_OK; LINE_TOO_LONG if it didn't fit in cap bytes (the line is skipped, the stream stays
 * usable); LINE_EOF when the peer closed; LINE_ERROR on errors and timeouts. */
int read_line(LineReader *r, char *line, size_t cap);

/* True if bytes are buffered that haven't been returned as lines yet. */
bool line_reader_has_data(const LineReader *r);

/* Sends all len bytes (send() may write fewer). Never raises SIGPIPE. */
bool send_all(int fd, const char *buf, size_t len);
bool send_str(int fd, const char *s);

/* Send/receive timeout; on Linux the send timeout also bounds connect(). */
void set_io_timeout(int fd, int seconds);
/* Disable Nagle: replies are small and should go out at once. */
void set_nodelay(int fd);

#endif
