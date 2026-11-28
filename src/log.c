#include "log.h"

#include <stdarg.h>
#include <stdio.h>
#include <time.h>

void log_message(const char *format, ...) {
  time_t now = time(NULL);
  struct tm tm;
  char time_str[32];
  localtime_r(&now, &tm); /* localtime() returns a shared static buffer */
  strftime(time_str, sizeof(time_str), "%d/%m/%Y %I:%M:%S %p", &tm);

  va_list args;
  va_start(args, format);
  flockfile(stdout); /* keep the timestamp and the message together when threads log at once */
  printf("[%s] ", time_str);
  vprintf(format, args);
  funlockfile(stdout);
  va_end(args);
}
