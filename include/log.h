#ifndef LOG_H
#define LOG_H

/* Prints "[dd/mm/yyyy hh:mm:ss AM] message" to stdout. Safe to call from several threads at once. */
void log_message(const char *format, ...) __attribute__((format(printf, 1, 2)));

#endif // LOG_H
